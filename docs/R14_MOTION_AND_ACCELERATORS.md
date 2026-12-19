# Repeating textures, pretrained flow and Snapdragon acceleration

Local r14 engineering measurements on Snapdragon X2 Elite Extreme, Adreno
X2-90 and Hexagon V81. These describe the source build. The download is
still r13. **Start with ordinary Sync frame generation** if you want the
finished enhanced picture interpolated. The pretrained trials are offline.

## Where the work happens

| Mode | Inputs | Generated output |
|---|---|---|
| Standalone | Two Windows Graphics Capture frames | Oryon computes one intermediate frame. No enhancement model needed. |
| Sync frame gen | Two completed, enhanced images | Oryon computes a midpoint after enhancement and composition. HexEn submits it before the newer completed image if the presentation queue has room. |
| Async prediction | Current unenhanced guide, older guides and recent corrections | Warp the lighting correction onto the current capture. No extra whole-frame presentation. |

The ordinary matcher uses ARM NEON. For HDR it matches on compact guides
and blends the signed FP16 scRGB samples from the actual inputs.
`--htp-motion` adds an optional V81 residual model to eligible tiles.
This is separate from the main enhancement graphs. Generated images do
not become future source frames. Sync interpolation adds latency because
it needs the later endpoint. See [player controls](../QUICKSTART.md#sync-frame-generation).

A [DXGI flip-model swapchain](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model)
owns the presentation buffers. HexEn fills them using its D3D11 device,
attaches the chain to a DirectComposition visual and calls Present1.
The [Windows composition engine](https://learn.microsoft.com/en-us/windows/win32/directcomp/architecture-and-components)
runs in DWM. The driver and Windows can assign eligible surfaces to
display planes. The Adreno GPU, display processor and video processor
have different jobs. A hardware flip can avoid extra desktop blending.
It does not compute optical flow.

## Matcher changes

The old local search tested offsets four pixels apart before refining
the winner. On a repeating pattern the wrong repetition could win
before the correct position was ever sampled. Standalone and Sync now
also test a shared motion proposal in the ordinary and learned paths.

1. Score integer endpoint translations up to 32 pixels in each direction
   at up to 16 dispersed landmarks. Cap each contribution to reduce
   sensitivity to foreground changes.
2. Refine the leading candidate and a close, distant rival at half-pixel
   endpoint positions. Reject ambiguous periods. Halving the displacement
   gives quarter-pixel precision at the midpoint.
3. For exact motion, check the two shifted guides including the tap
   borders. For filtered motion, require agreement on separate landmarks,
   then check six local groups of pixels against the unshifted pair.
   Preserve local matching for independently moving or unsupported tiles.
4. Keep the existing cut rejection and per-pixel safeguard for text and
   occlusions. Only send unresolved eligible tiles for optional refinement.

A second camera proposal checks for centered roll when the translation
estimate is unavailable. It searches about ±4.6 degrees between real
frames, checks a second set of landmarks in each quadrant, then tests
8 × 8 regions at quarter-pixel precision. Unverified regions fall back
to ordinary 24 × 24 matching. Both standalone and Sync use the same
guarded SDR or scRGB renderer. See the [follow-up](R14_FLOW_PORTS.md#native-integration).

### Accuracy checks

Generated 2880 × 1800 repeating chart. Values are mean absolute RGB
error in 8-bit levels, lower is better. The previous and revised ordinary
matcher used the same endpoints. Both directions of the revised player
gave the numbers shown. These are stress cases, not a game quality score.

| Endpoint displacement | Prior ordinary | Revised ordinary | Revised with V81 refinement enabled |
|---|---:|---:|---:|
| 6 pixels | 34.384 | 0.908 | 0.908 |
| 5 pixels | 33.273 | 1.160 | 1.160 |
| 4.5 pixels | 29.162 | 1.396 | 1.396 |
| Static | 0 | 0 | 0 |

The 4.5-pixel case formerly scored 29.192 with learned refinement too.
The new matcher validated 318,600 filtered tiles across 36 pairs and
needed zero neural calls on that chart. The small moving patch still
used the 512-row graph. The new replay checks the last midpoint in
each direction so an asymmetric match cannot pass on its good direction.

Independent 960 × 600 testing withheld 34 midpoints per scene across
seeds 11 and 29. With fractional motion, changing illumination, parallax
and a moving foreground, ordinary error improved from 2.3872 to 2.1624.
With the optional network it improved from 1.9934 to 1.9800. In the
whole-pixel lighting scene ordinary error rose from 0.8665 to 0.8693.
The first attempt scored 0.9750 there. The held-out agreement test
removed most of that regression.

## Clair Obscur · Expedition 33

Window WGC, 2880 × 1800 HDR, Preset B 320 → 384. Eight 12-second
Sync runs in reversed order. No game captures saved. The scene was not
locked, so these are descriptive comparisons. Mean step is the average
of each run's midpoint processing time per check. Fresh/s measures real
corrections. Shown FPS uses only complete steady-window overlay traces.

| Sync matcher | Step (ms) | Fresh/s | Midpoints submitted in both runs | Shown FPS by run |
|---|---:|---:|---:|---|
| Prior ordinary | 11.61 | 14.07 | 301 | 27.14, 29.57 |
| Revised ordinary | 10.46 | 14.34 | 312 | 28.67, 27.40 |
| Prior learned | 13.14 | 13.36 | 258 | 26.83, unavailable |
| Revised learned | 12.42 | 13.82 | 282 | 25.38, 25.56 |

Three source traces and one overlay trace were discontinuous. No missing
rates were filled in. The seven complete overlay traces reported PresentMon
mode 8, hardware-composed independent flip. The two revised learned runs
recorded zero accepted global pan tiles. Their 226 on-time motion fields
and 56 expirations reflect ordinary local work. The chart shortcut doesn't
explain timing differences in that gameplay scene. There is no evidence
of a sustained game FPS gain.

In a separate 10-second quarter-rate Async run, enhancement occupancy
deferred 50 requests. Of 101 motion executions, 50 delivered before the
900 µs budget and 51 expired. Another 26 requests had no eligible work.
Use spare capacity opportunistically. Keep the real correction first.

## Pretrained trials

A four-thread ARM64 CPU screen used generated images only. For each
model, eight source pairs and eight finished Sync pairs supplied known
middle frames. Six additional pairs covered three pans in both directions.
Inputs were resized and padded. Motion was applied to the 960 × 600
endpoints using a common guarded blend. The table reports mean absolute
RGB error. Model timings are medians across the 22 pairs after warmup,
excluding the full-resolution warp. The backends and outputs differ.

| Model and width | CPU ms | Originals | Finished Sync | 4.5 px chart |
|---|---:|---:|---:|---:|
| Nano v17, 192 | 21.86 | 1.98 | 2.57 | 7.02 |
| Nano v17, 384 | 47.59 | 1.98 | 2.57 | 7.02 |
| NeuFlow v2, 192 | 94.15 | 0.92 | 2.21 | 10.23 |
| NeuFlow v2, 384 | 388.67 | 2.51 | 2.26 | 15.81 |
| NeuFlow v2, 192, two fine iterations | 59.21 | 0.97 | 2.25 | 12.00 |
| RIFE Lite first stage, 192 | 7.71 | 1.84 | 2.39 | 1.96 |
| RIFE Lite first two stages, 192 | 16.76 | 1.20 | 2.24 | 3.15 |
| RIFE Lite, 192 | 22.16 | 1.02 | 2.17 | 8.77 |
| RIFE Lite, 384 | 81.20 | 0.90 | 2.12 | 1.66 |

[Nano v17](https://github.com/Deadly-pro/open-Frame-gen/tree/05f0706fd92d627ba5b7a09934dafae053ea53b4)
used the author's PyTorch model including its internal warp. The
[NeuFlow v2 model](https://github.com/neufieldrobotics/NeuFlow_v2)
used the [published safetensors](https://huggingface.co/Study-is-happy/neuflow-v2)
at revision `79ae2f4589456d4d369aaef4955c7db5918c3436` and FP32 CPU
inference. Its current-to-prior endpoint flow was converted to an
approximate midpoint using a constant velocity assumption. This is a
test of that adapter, not a score for native optical flow. The
[RIFE 4.22 Lite](https://github.com/hzwer/Practical-RIFE) tests used local
ONNX Runtime flow exports with the RGB decoder output excluded from
scoring. RIFE is useful as an offline reference. None of these models
runs automatically in the player.

The [pretrained Hexagon comparison](R14_FLOW_PORTS.md) follows these CPU
runs with four V81 ports, a C++ midpoint renderer and a separate test
of centered camera rotation.

### SME on Oryon

The benchmark replaces all seven 1 × 1 convolutions in Nano with explicit
FP32 FMOPA instructions. The rest stays in PyTorch. The DLL checks for
SME and a 512-bit streaming vector length. It fails if the kernel cannot
run. This targets dense channel mixing and leaves NEON pixel work alone.

Interleaved 24-run trials on generated inputs, four CPU threads. Each shape
executed 189 SME calls including three warmups. The largest measured
difference in flow was zero. The two trials ran under different system
loads. Do not compare either directly with graph-only measurements.

| Input | Trial 1 PyTorch → SME (ms) | Trial 2 PyTorch → SME (ms) |
|---|---:|---:|
| 192 × 128 | 12.80 → 9.92 | 27.56 → 26.76 |
| 384 × 256 | 27.09 → 26.18 | 63.38 → 58.11 |

### Nano on Hexagon

The isolated prototype converts the pretrained encoder, attention gate,
decoder and motion head into one 43-node W8A16 graph per input size.
Resize to the model input, final flow upsampling, warping and presentation
are outside the measurements. Eight generated calibration pairs, four
held-out pairs and 150 timed graph executions per shape. The compiled
graphs used zero-copy ION with a fixed performance vote.

| Input | Median | p95 | Mean absolute error vs float (X, Y, blend logit) |
|---|---:|---:|---|
| 192 × 128 | 0.092 ms | 0.132 ms | 0.000169, 0.000278, 0.00550 |
| 384 × 256 | 0.191 ms | 0.213 ms | 0.000127, 0.000218, 0.00367 |

The first export reversed the sign of negative responses because the
PReLU slope code exceeded signed 16-bit range. A representable positive
code fixed the error. Validate raw motion channels and the blend logit
before using any timing. These are model output units before upsampling.
The Nano graph was not used during the game runs.

## Other hardware

The [Qualcomm product brief](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Snapdragon-X2-Elite-Product-Brief.pdf)
identifies separate Adreno display and video processors and a Spectra
camera ISP. The local probe checked the Windows interfaces on this driver.

* **Display processor.** Both windowed and fullscreen hardware composition
  were advertised. Preserve opaque, exact-size surfaces where possible.
  See the [display experiments](R13_DISPLAY_LAB.md).
* **Video motion estimation.** The [D3D12 feature query](https://learn.microsoft.com/en-us/windows/win32/medfound/direct3d-video-motion-estimation)
  succeeded but returned zero supported block sizes and precisions for
  NV12, P010, BGRA8 and RGBA16F. No usable video motion estimator was exposed.
* **Video processing.** At 1080p and 2880 × 1800, 30→60 and 60→120,
  the [D3D11 conversion flags](https://learn.microsoft.com/en-us/windows/win32/api/d3d11/ne-d3d11-d3d11_video_processor_processor_caps)
  advertised no interpolation. NV12, P010 and BGRA8 could be inputs and
  outputs. RGBA16F was output-only. A useful future test is downscaling an
  SDR motion guide. Avoid a lossy HDR round trip. Driver support alone
  does not establish which physical engine performs a blit.
* **Camera ISP and sensing hardware.** The [Windows camera transform path](https://learn.microsoft.com/en-us/windows-hardware/drivers/stream/dmft-design)
  is for camera sources. No supported route was identified for processing
  arbitrary Windows Graphics Capture surfaces through Spectra.
* **Copy queues.** A [D3D12 copy queue](https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization)
  could overlap small guide transfers with rendering. Test interop,
  resource transitions and fence waits before migrating the D3D11 player.

## Reproduction

Use a source checkout and the [existing motion setup](R14_FRAME_GENERATION.md#reproduce-from-a-source-checkout).
For each player comparison supply the matching prior build. The SME and
V81 tests need an ARM64 PyTorch interpreter, a trusted reviewed source
file defining NanoModel and the locally supplied v17 state dict. Source
and DLL paths execute code. The test scripts never download weights.

```powershell
$cc = .\.venv\Scripts\python.exe -c "from scripts.run_universal_overlay import COMPILER; print(COMPILER)"
New-Item -ItemType Directory -Force results\motion-lab | Out-Null
& $cc -O3 -std=c++17 -static native/video_caps_probe.cpp -o results/motion-lab/video.exe -ld3d11 -ld3d12 -ldxgi
.\results\motion-lab\video.exe
& $cc -O3 -std=c++17 -static -shared native/motion_sme.cpp native/motion_sme.S -o results/motion-lab/motion_sme.dll
& $armPython -B scripts/bench_nano_sme.py $nanoSource $checkpoint results/motion-lab/motion_sme.dll --rounds 24
.\.venv\Scripts\python.exe -B -m scripts.bench_nano_htp $nanoSource $checkpoint --torch-python $armPython
.\.venv\Scripts\python.exe -B -m scripts.profile_midpoint $motion
.\.venv\Scripts\python.exe -B -m scripts.bench_motion_htp $motion --standalone-only
.\.venv\Scripts\python.exe -B -m scripts.pace_motion_game --pid $gamePid --motion $motion --baseline $before --sync --arms old-native native after before before after native old-native
```
