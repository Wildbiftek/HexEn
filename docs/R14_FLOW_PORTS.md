# Pretrained motion on Hexagon V81

**Keep the native matcher as the player default.** The lab runs four
pretrained models on a local Snapdragon X2 Elite Extreme. None earned
a general replacement. The strongest low-cost lead was a source-only
test for rotation around the center of the screen.

## What was compared

The native control uses the real standalone `--render-batch` path. Each
comparison uses the same two generated 960 × 600 BGRA8 endpoints and a
held-out true midpoint. The learned paths estimate motion on 384 × 240
guides padded to 384 × 256 and sample the original endpoints at full
resolution. A common disagreement check protects stationary pixels and
falls back to a blend if the two warped source colors diverge. The test
scores the fields and masks with this renderer. It omits IFRNet's RGB
residual and RIFE's rendered frame.

* Twelve separate pairs calibrate activation ranges. No fitting or
  checkpoint training occurs.
* Thirty development pairs cover lighting and occlusion, fractional
  translation with independent foreground motion, repetitive pans in
  both directions and a rotating background behind a moving rectangle.
* Fourteen more pairs change the texture, foreground, HUD and motion.
  Six use different roll angles, four combine roll and translation and
  four translate without roll. The selector was fixed before this test.

Mean absolute RGB error uses the 0–255 scale and equal weight per pair.
Lower is better. The two sets deliberately have different motion mixes.

| Motion source | Development | Additional 14 | Repeating pans | First rotations |
|---|---:|---:|---:|---:|
| Native | 2.688 | 2.592 | 1.483 | 6.151 |
| RIFE Lite, 4 stages | 4.344 | 4.853 | 1.968 | 11.082 |
| RIFE Lite, 3 stages | 3.934 | 4.809 | 2.005 | 10.808 |
| NeuFlow v2, 8 fine updates | 5.419 | 1.369 | 17.891 | 1.720 |
| FastFlowNet | 8.301 | 4.697 | 20.382 | 8.865 |
| IFRNet-S | 3.597 | 3.078 | 8.861 | 1.952 |
| Native with analytic roll on accepted pairs | 1.567 | 1.825 | 1.483 | 1.948 |

NeuFlow did well with mixed motion on the new texture but made large
errors on repetitive pans. Cutting its fine updates to two raised the
development mean to 7.798. For RIFE the third stage gave a useful
tradeoff on fractional movement, scoring 1.674 against 3.003 for four
stages and 2.038 for native. The fourth stage improved repetitive pans.

## Cost on the test machine

Median milliseconds on the development pairs. HTP time sums the actual
interleaved graph calls for each pair before taking the median. It omits
buffer copies at the bridge. The host model column includes those calls,
quantization, transfers and Python/PyTorch operations between graphs.
It excludes endpoint preparation and final full-resolution rendering.
The C++ column measures from input BGRA buffers to the generated buffer
including all host work and device calls. For RIFE and IFRNet-S it is
a separate native evaluation of the same quantized graphs.

| Path | HTP via Python | Host model with HTP | Complete C++ |
|---|---:|---:|---:|
| Native matcher | — | — | about 0.5 |
| RIFE Lite, 4 | 2.61 | 62.69 | 18.13 |
| RIFE Lite, 3 | 1.92 | 34.10 | 13.38 |
| NeuFlow v2, 8 | 5.67 | 46.89 | — |
| FastFlowNet | 2.29 | 33.80 | — |
| IFRNet-S | 5.25 | 25.23 | 15.26 |

These are local synthetic SDR measurements. They exclude capture, game
workload, the enhancement network, presentation and display delay. The
two missing native implementations still use CPU PyTorch between HTP
stages. Their model times alone exceeded the native control. Timings
vary with host load and power state. No game FPS, HDR fidelity or energy
claim follows from them.

## What worked

* **RIFE Lite.** One encoder called twice and four successive refinement
  graphs. A 4 × 4 stride-two transpose convolution becomes four 3 × 3
  phase filters and a depth-to-space operation. CPU warps use only the
  source samples needed by the next level. The complete adapter checks
  normalized flow and mask against ONNX Runtime on four pairs.
* **NeuFlow v2.** Fifteen partitions include convolutions, projected
  attention, softmax, recurrent refinement and the upsampling network.
  Layer normalization, GELU, correlation lookup and convex upsampling
  stay on the host. Splitting sensitive input filters into a coarse W8
  convolution and a W8 remainder reduced median flow deviation from
  1.459 to 0.060 guide pixels at width 192 with two fine updates.
* **FastFlowNet.** Fold channel shuffles into expanded three-group
  kernels. Construct the 53 sparse correlations and resample on the host.
  Both endpoint estimators use one backward field projected halfway under
  constant velocity. Their numbers include the limitations of that
  conversion.
* **IFRNet-S.** Reuse a four-output feature pyramid for both endpoints.
  Varying signed activation slopes gave large errors in the direct PReLU
  lowering. Express the negative branch with diagonal pointwise filters.
  Median deviation fell from 9.887 to 0.062 guide pixels at width 192.
  The C++ decoder samples the quantized pyramid directly.

The width-192 ablations used the first 22 non-rotation pairs.
Deviations compare quantized and floating-point **fields**, separately
from the midpoint image quality scores. The floating-point adapters for
FastFlowNet and IFRNet-S were also checked on a shifted random pair
against locally adapted upstream inference code. Maximum differences
were below 0.00003. The CPU reference used a PyTorch correlation in
place of the CUDA extension and exposed IFRNet's flows before RGB synthesis.

## A cheaper rotation path

Search a sparse grid for centered rotation within roughly ±4.6 degrees
between endpoints, then refine the leading estimate. Require a large
improvement over the unshifted pair on separate samples in all four
quadrants. The check uses the two inputs only, with no model or target
image. It took about 0.08 ms and selected 8/30 and 6/14 pairs. It declined
the combined translations. It also declined 56 identical and 56 mismatched
pairs in separate checks.

The lab compares selecting a learned result and directly warping by
opposite half angles. With native fallback, the first set scored 1.568
for selective IFRNet-S and 1.506 for selective NeuFlow. On the extra
pairs those scores became 3.130 and 1.970. Direct rotation with the same
fallback scored 1.825. The rigid warp alone took roughly 2–3 ms when
selected. Selection scores replay measured outputs. No live scheduling
or frame deadline is assumed.

## Native integration

The player now uses centered roll as a local motion proposal in standalone
and Sync midpoints. The earlier analytic replay above rotated the entire
background. The integrated matcher checks 8 × 8 blocks and falls back to
the local search for unsupported motion. A valid pan takes precedence
in ordinary matching. Cut rejection and the per-pixel disagreement guard
still apply. The diagnostic logs count roll pairs and supported parent
tiles. The regular player does not import the NeuFlow research DLL.

| Actual player render, 960 × 600 | Previous matcher | With roll | With roll and NeuFlow proposals |
|---|---:|---:|---:|
| Development, 30 pairs | 2.688 | 1.836 | 1.851 |
| Additional 14 pairs | 2.592 | 2.313 | 2.335 |

For the eight original roll pairs, RGB error went from 6.151 to 2.956.
For the six additional roll pairs it went from 2.975 to 2.324.
Translation, combined motion, repetitive pans and the lighting cases
retained their previous scores. Some small rotations still favored the
previous matcher. The additional set was used during refinement, so it
is no longer an independent estimate for the integrated algorithm.
Tests cover reversed motion, a fixed HUD, odd height and partial edge tiles.
The signed FP16 path also preserves highlights and negative channels.

### Native NeuFlow v2 runner

The 384-wide trial binds the existing 15 graphs directly to checked
ION buffers. It shares the coarse correlation volume between initial
matching and recurrent lookup, caches quantized GELU transfer tables,
and keeps normalization, resampling and state updates on the CPU.
The native adapter uses eight fine updates. It proposes a shift per
tile and verifies it on the real guides before using it. Neither the
model nor the full flow field is required by the shipping matcher.

On the 44-pair synthetic replay, plain NEON field generation took
23.69 ms median. Two runs of the first SME implementation took 21.47
and 20.88 ms. Packing features in 32-column panels and reusing each
load across four SME accumulators cut the field to 14.63 and 14.48 ms.
Correlation alone fell from 7.39 and 7.24 ms to 2.10 and 1.88 ms.
Using two workers gave similar field times (14.47 and 14.64 ms) and
slightly slower total rendering. Keep the single-worker packed kernel
in the trial. Both SME versions scored 5.496 and 1.372 with the common
dense renderer. The earlier Python adapter scored 5.419 and 1.369.
These implementations are close in this test and are not bit-exact.

### Clair Obscur timing

Standalone frame generation, 2880 × 1800 borderless HDR, timed window
capture and PresentMon counters only. Each arm ran for ten seconds.
The first comparison ran previous, roll, NeuFlow and then the reverse.
Each row averages two runs. Source and overlay rates describe different
processes. The overlay rate includes originals and generated images.

| First comparison | Source submits/s | Overlay displayed/s | Processing ms/check |
|---|---:|---:|---:|
| Previous matcher | 24.77 | 35.90 | 7.03 |
| With roll | 21.09 | 29.99 | 7.35 |
| With roll and initial SME NeuFlow | 24.84 | 34.38 | 29.67 |

No qualifying roll occurred during those game runs. They measure the
cost of checking the scene. Source rates varied substantially, so the
differences in displayed rate cannot be attributed to the matcher alone.
Inspect camera roll, off-center turns, zoom, scene cuts and HUD stability
visually before inferring a gameplay quality gain.

After packing SME panels and moving the minimum-change test ahead of the
angle search, a second session ran native, packed NeuFlow, packed NeuFlow,
native. The game had restarted, and the test suite ran in the background
during the second session. Treat these as separate, short comparisons.
A lab session also hit a transient tensor parsing error before the packed
comparison. The unchanged input loaded on retry and the six subsequent
replay runs completed. The cause remains unconfirmed.

| Final comparison | Source submits/s | Overlay displayed/s | Processing ms/check |
|---|---:|---:|---:|
| With roll | 25.16 | 36.23 | 9.27 |
| With roll and packed SME NeuFlow | 22.49 | 32.44 | 32.63 |

Across 321 packed estimates, the field cost averaged 21.52 ms including
6.42 ms inside HTP calls and 3.57 ms for correlation. The first session
averaged 8.77 ms for correlation over 322 estimates. The faster calculation
did not translate into a cheaper full player check in these two sessions.
The final comparison also saw no accepted roll. PresentMon reported no
dropped overlay submissions in the measured windows. The player still
superseded captures. That metric does not mean every source frame was
displayed twice. No game frames were saved. These results support retaining
the native path and testing a smaller motion estimator only on unresolved
regions before considering a player option.

## Reproduction

Use the source checkout, the V81 SDK, the ARM64 native toolchain and
a separate ARM64 Python with NumPy, PyTorch and ONNX Runtime. The main
environment needs NumPy and ONNX. Supply local checkpoints and reviewed
source only. The benchmark executes the NeuFlow Python definition.
No weights are fetched or bundled.

* [RIFE 4.22 Lite](https://github.com/hzwer/Practical-RIFE) needs the
  self-contained five-input ONNX export with the two flow concatenations
  and sigmoid named in `rife_weights`. The lab can expose these intermediate
  outputs on a private working copy.
* [NeuFlow v2](https://github.com/neufieldrobotics/NeuFlow_v2) uses the
  source directory containing `NeuFlow/neuflow.py` and
  [model.safetensors](https://huggingface.co/Study-is-happy/neuflow-v2)
  at revision `79ae2f4589456d4d369aaef4955c7db5918c3436`.
  The test used a local `NeuFlow/offline.py` with the Hub mixin removed.
* [FastFlowNet](https://github.com/ltkong218/FastFlowNet) uses
  `fastflownet_ft_mix.pth`. [IFRNet-S](https://github.com/ltkong218/IFRNet)
  uses the [Vimeo90K checkpoint mirror](https://github.com/Fannovel16/ComfyUI-Frame-Interpolation/releases/tag/models)
  named `IFRNet_S_Vimeo90K.pth`. Both load as tensor-only state dictionaries.

```powershell
$common = @('--arm-python', $armPython, '--width', '384', '--holdout')
.\.venv\Scripts\python.exe -B -m scripts.bench_flow_ports rife --source $rifeOnnx @common
.\.venv\Scripts\python.exe -B -m scripts.bench_flow_ports rife --source $rifeOnnx --levels 3 @common
.\.venv\Scripts\python.exe -B -m scripts.bench_flow_ports neu --source $neuRoot @common
.\.venv\Scripts\python.exe -B -m scripts.bench_flow_ports fast --source $checkpoints @common
.\.venv\Scripts\python.exe -B -m scripts.bench_flow_ports ifr --source $checkpoints @common
```

Add `--native-neu` to the 384-wide NeuFlow command for the ARM64 CPU
and Hexagon comparison, including the separate benchmark player. It
requires Windows SME support and 512-bit streaming vectors. The ordinary
player has no dependency on the trial DLL. With the new numbered NeuFlow
directory in `$neuRun` and the pre-roll player in `$before`, run this
timing-only comparison on a focused HDR game window.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.pace_motion_game --pid $gamePid --baseline $before --neu $neuRun --seconds 10 --arms old-native native neu neu native old-native
```

The output goes to a numbered directory under ignored
`results/flow-lab/validation` or `results/flow-lab/turn` without the extra
pairs. Inspect `summary.json`, `baseline.json`, `prepare.json` and
`device.json`. The driver lints every graph before compilation, checks
the HTP power vote and ION bindings and fails if hardware calls are
missing. `--cpu-only` ends after preparation and the native control.
Keep the entire working directory private. It includes model-derived data.
