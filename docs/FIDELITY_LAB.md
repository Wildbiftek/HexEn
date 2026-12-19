# HexEn fidelity lab

Choose a reference first. Compare the neural result on matched inputs for a model change. For presenter changes, test the reconstructed image and check that fresh source frames reach the [display path](R13_DISPLAY_LAB.md).

The [signed V81 profiler](V81_COMPILER_PROFILE.md) collects matched diagnostic timelines and tests Q/K normalization against the existing clean controls.

See [Neural history](NEURAL_HISTORY.md) for the recurrent input experiment, including its motion masks, stability probes, tapped activations and separate T0 parity gate.

The lab works on private copies of stock unified bundles. It never installs a context, imports weights, changes a player profile, or trains a model. Keep the whole `results/fidelity_v1/` directory private. It can contain tensors, fitted ranges, compiled contexts, paths and gameplay crops. The source distribution ships the tools and configuration only.

See [A640 scheduling](A640_SCHEDULING.md) to reproduce the 544-wide diagnostic, compare exact partitions or verify a five-grid A640 trial through the normal player.

For [the O3 grid study and five-stage A640 option](PRESET_A_GRID_STUDY.md), use the `realtime` command to test the smaller grids and `gap_duel` to compare two verified ladders.

The [packed interior study](PACKED_INTERIOR.md) covers individual C128–C1024 cuts, U16 layout checks, memory estimates, strip streaming and registered handoffs on A448 and A512.

## Reproduce on Windows ARM64

Use a source checkout with the local ARM64 toolchain, signed QAIRT runtime, both original unified bundles and their complete graph directories. The independent offline and diagnostic-size exports also need the matching extracted local data. Leave the NPU free. Separate processes in this lab share a device lock. Other programs do not observe it. Compilation can run on several CPU cores and can affect thermals. Use one compiler worker and repeat after cooling before making a small latency claim.

Edit [the versioned presets](../scripts/fidelity_v1.json) or pass `--config` with a private copy. From the repository root, these commands use the same interpreter as the launcher. The frame list in this example stays under ignored results.

```powershell
$frames = 'results/npu_main/unique.txt'
.\HexEn.ps1 --fidelity quick --dry-run
.\HexEn.ps1 --fidelity numerical --grids 384 --frames-list $frames
.\HexEn.ps1 --fidelity quick --frames-list $frames
.\HexEn.ps1 --fidelity c32 --frames-list $frames
.\HexEn.ps1 --fidelity cliff --frames-list $frames
.\HexEn.ps1 --fidelity dynamic --frames-list $frames
.\HexEn.ps1 --fidelity fidelity-first --frames-list $frames --jobs 2 --resume
.\HexEn.ps1 --fidelity report
```

| Preset | Scope |
| --- | --- |
| numerical | Stock repeat, individual heads and sites, local FP64, recovered-weight comparisons, signed branch isolation. Defaults to all five grids. |
| quick | Each preset at 384, entry, first interior site, V2, V3 and V4 against V0. |
| c32 | Each pure V4 site and conditional same-tier masks, with new measurements for combinations. |
| cliff | Installed and fresh ladders, reversed A, isolated builds, sizing, counters, cuts, interior schedules. O3 at A640 stays excluded. Omitting frames runs the timing investigation only. |
| dynamic | Individual sites, alternative heads, grouping, width, selective U16 value mixing, adapter and two-consumer experiments. A joint run requires eligible single trials. |
| fidelity-first | Wider independent grid search and A640 study. Gradient training stays closed. |

The local cache is automatic. Estimated times from dry runs cover candidate builds only. One full ladder can require an hour or longer, with additional time for isolated builds. Allow tens of GiB of scratch space. Use `--limit` to cap the number of candidate records in a search. Controls, reference builds and diagnostics have independent costs. Failed candidates are recorded separately. Use `--retry` for failed compiles.

More focused commands are useful while a ladder builds.

```powershell
.\HexEn.ps1 --fidelity baseline --grids 384
.\HexEn.ps1 --fidelity c32 --families a --grids 384 --blocks b00 b01 --frames-list $frames
.\HexEn.ps1 --fidelity numerical --families b --grids 384 --formula V2 --width 8 --precision 16 --frames-list $frames
.\HexEn.ps1 --fidelity quick --families a --grids 640 --formula V0 --schedule c64r6 --frames-list $frames
.\HexEn.ps1 --fidelity numerical --families b --grids 384 --formula V2 --mix-bits 16 --frames-list $frames
.\HexEn.ps1 --fidelity windows
.\HexEn.ps1 --fidelity branches --frames-list $frames
.\HexEn.ps1 --fidelity offline --frames-list $frames
.\HexEn.ps1 --fidelity replay --grids 512 640 --frames-list $frames
.\.venv\Scripts\python.exe -B -m scripts.fidelity_matrix --frames-list $frames
.\.venv\Scripts\python.exe -B -m scripts.fidelity_ladder --schedule c64r6 --frames-list $frames
.\.venv\Scripts\python.exe -B -m unittest discover -s tests -p test_fidelity.py
```

Use `--mask` with a saved private `trial.json` and include its preset and grid. The runner rechecks the constituents of a combination. Use `--schedule e3d4` on grids with a compatible strip-tuner contract. Other controls include `--seed`, `--runs`, `--rounds`, `--count` for local reference frames and `--jobs`. The `branches` command needs the corresponding completed entry trial and uses the available final heads. An independent `windows` probe uses random inputs and charges its own invocation overhead. It is not a complete player benchmark.

## Input contract and references

The frame list accepts a path per line to headerless 2880 × 1800 BGRA. Paths resolve relative to the list. Group successive files by a shared stem ending in `_fNN`. Use three or more distinct scenes. The first is calibration, the next is validation, and remaining scenes are locked final checks. For explicit splits use a local JSON file of this form, with two or more frames per scene. Image bytes cannot repeat across scenes.

```json
{
  "calibration": { "c0": ["c0-0.bgra", "c0-1.bgra"] },
  "validation": { "v0": ["v0-0.bgra", "v0-1.bgra"] },
  "final": { "f0": ["f0-0.bgra", "f0-1.bgra"] }
}
```

1. **Compatibility** uses the actual player. Compare reset, fixed stock history and each renderer's evolving history. Diagnostic builds save input, original proxy, raw U16, applied history coefficient, history state, decoded edit and rendered BGRA. A mismatch in any required output blocks the byte-matched tier. Private worst-frame strips show the source, stock, test and a signed difference centered at 128 with gain 16.
2. **Local arithmetic** uses captured, dequantized inputs and probabilities with the exported weights, in FP64. Hold the probability rows fixed. Run the original and reassociated orders using the same zero padding, phase and crop. The precision simulator assumes round-to-nearest-even followed by saturation. Its clip counts are predictions. An endpoint in a captured integer tensor alone does not establish clipping.
3. **Recovered-weight comparison** uses the local offline reconstruction with its explicit half rounding and publication grid, bilinear proxy and reset features. It compares a matched input for all tested graphs. It is a separate proxy control with different numerics from the live renderer. Native end-to-end reference accuracy remains unknown.
4. **Effect preservation** measures the signed change relative to the same source. The relative denominator is the RMS stock edit, with a one-level floor in 8-bit RGB. Below the floor report absolute errors. Temporal MAE uses the difference of consecutive RGB changes. Stationary and moving bins use source luma differences, without optical-flow alignment.

The preliminary near screen requires PSNR ≥50 dB, MAE ≤0.30, relative edit RMS ≤2% and temporal MAE ≤0.25. The experimental settings are 45 dB, 0.80, 5% and 0.50. Apply thresholds to every frame and scene. A separate conservative history guard uses one raw logit code, the 1/4 logistic derivative bound and the 0.30 temporal gain, with a small float tolerance. This is an engineering guard. It has no perceptual calibration. Missing visual or live checks stay unverified. An aggregate image score cannot overrule a history failure.

## Graph contracts

At 384 the full feature grid is 384 × 224 and its first pooled tensor is 192 × 112 × 32. In B, the eligible sites are 00, 01, 02, 28, 29 and 30. In A they are 00–04 and 66–70. The inventory traces both projections, shared input, normalization, softmax, second matmul, width, per-head windows, postprojection, residual and side uses. Unknown graphs, extra value consumers and nonzero biases fail closed. The builder requires a recognized exporter layout. It never edits a shared weight in place.

The U16 raw entry add feeds a nonoverlapping 2 × 2 average with no edge padding. B separately converts the same raw feature to U8 before the last merge. A sends it directly to the adapter multiply. The later half-grid skips at B02 and A04 have distinct consumers. The decoder input scale is already absorbed into B29 or A69. The distributed head already computes the projected and residual branches separately. Each experiment keeps the full-resolution adapter.

- V0 is stock. V1 moves the existing projection before value mixing. V2 folds the two matrices into C4. V3 joins the value and residual projections into C8, sends only four lanes through attention, then restores both branches. B has an extra conversion on the residual input. V4 symmetrically requantizes the original feature, mixes C32 and applies the folded matrix. V5 uses a physical 64-channel join and one output convolution. All matrix folds use dequantized deployed weights. An independent FP64 reference checks the real-valued identity. Integer parity requires measurement.
- V7 uses the signed independent window axis with the outer dimension fixed to one. V6 has a CPU-only NEON control. Eight independent C4 products cost 131,072 useful MACs. A dense cross-product costs eight times as much. Do not infer physical tile usage or HVX execution from a shape.
- M1 rescales both decoder contributions and compensates the last FFN weight rows and residual scales. M2 retains the multiply and only rescales safe channels. D4 shares each strip's raw result between pooling and the original shortcut. D1–D3 are local algebra controls for the pooled branch. The full-grid shortcut still needs all rows. The local Haar identity does not license discarding detail.
- The independent A640 controls split U16 pointwise FFNs or partition whole, already padded 8 × 8 windows. Splitting never crosses a softmax or changes its key domain. A640 keeps O2, the original activation policy and per-graph DLBC. Check both aligned and shifted blocks before retuning.

## Reading results and rollback

`decisions.json` records per-target defaults. `candidates.csv` contains paired timing, fidelity, worst frames and the existing strip tuner's rejection reasons. `local-reference.csv` and `recovered-reference.csv` describe separate precision controls. In `cliff/`, inspect `scaling.png`, `scaling.csv`, `cuts.csv`, `blocks.csv`, `rotating.json` and `report.json`. Timing measurements of cuts overlap. Do not sum them. Compiler spill allocation is distinct from measured memory traffic. BASIC counters nest inside the host call.

An isolated result never changes playback. The existing exact tuner requires byte parity, no extra spill, no worse p95, at least 1% median improvement, a win in at least three quarters of paired rounds and no regression on comparable energy evidence. A finalist still needs the full production graph order, all presets, locked scenes and live confirmation. The lab leaves the installed bundle alone. Continue starting HexEn normally for stock behavior. There is no automatic promotion, user-profile edit or silent fallback to a different model.
