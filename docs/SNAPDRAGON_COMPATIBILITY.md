# Snapdragon compatibility profiles

**r15 Double Clutch.** Auto and DX12 select Overlap on eligible X2 systems with an opaque FP16 Hybrid window, capture exclusion, stall-aware refresh and two presentation slots. X / V73 keeps Compatible. The native Vulkan results apply only to the tested X2 driver. [See activation rules and probe limits](R15_PIPELINE.md#choose-a-rendering-path).

The player selects a profile at startup and checks the actual D3D11 device
again after capture recovery. **Compatible** keeps CPU composition and
the padded DirectComposition swapchain. An inactive control can still
show its current state. Hover over Output or Sync frame gen for the reason.

| Feature combination | Snapdragon X · Hexagon V73 | Snapdragon X2 · Hexagon V81 |
|---|---|---|
| CPU path | ARM64 NEON and FP16. No SVE or SME requirement. | Same player path. SVE2 and SME were exposed on the test machine. |
| Example Adreno | [X Elite X1-85, DirectX 12](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Product-Brief-Snapdragon-X-Elite.pdf#page=2) | [X2-90, DirectX 12.2 Ultimate, Vulkan 1.4 and OpenCL 3.0](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Snapdragon-X2-Elite-Product-Brief.pdf#page=3) |
| Preset B startup | V73 bundle (`fast` 3-grid onboarding), 384 single pass, 1.75× Boost, 4–6 CPU threads, 250 µs FastRPC poll, 24/32 W AC thermal bands | V81 bundle, 640 single pass, 1.35× Boost, 8 CPU threads, 37/48 W AC thermal bands |
| Preset A startup | 320 single pass, 1.75× Boost | 384 single pass, 1.35× Boost |
| Manual Async, Local motion, Half+ | Native CPU warp, preview | Native warp. Optional V81 tile refinement with a matching local bundle and driver. |
| Output | Compatible only in this profile | Auto, DX12, DX11 or Compatible if the Adreno checks pass. Otherwise Compatible only. |
| HDR controls | Require FP16 textures, sampling and rendering | Same checks. Actual scRGB swapchain creation and color-space support are checked separately. |
| Standalone and Sync frame generation | Native NEON motion, preview. No V81 bundle. | Native NEON motion. Optional small V81 residual model. |
| Sync midpoints | Require a waitable two-slot queue, no mailbox | Same. The default queue can be promoted to two slots on demand. |
| Dense NeuFlow or SME kernels | Unavailable | Separate benchmark executable only. No regular overlay switch. |

Fresh settings use Async, Quality, Local motion, HUD Guard and (on supported X2 windows) Framewarp Auto. The X profile uses extra Boost to increase lighting strength without scheduling another inference. X2 starts on single-pass 640 (falling back to the bundle default if 640 is absent). Saved selections and explicit options can override these starting choices. Reference bundles retain their own presets.

An explicitly incompatible model architecture is filtered from the model
list. Older untagged bundles still go through the runtime loader. The
first generation has not been validated on this machine. Its V73 profile
keeps DLBC off and uses the V73 runtime and memory limits. Profile tests
cover both generations. They cannot confirm the behavior of a V73 driver.

## Hardware and driver checks

* The regular ARM64 build targets Armv8.6-A with FP16, dot product and
  I8MM. Pixel composition and motion use NEON. On the X2 Elite Extreme
  test machine Windows reported NEON, FP16, dot product, I8MM, SVE, SVE2
  and SME. SME2 was absent. The packed SME experiment also checks for a
  512-bit streaming vector length. On X, do not assume SVE2 or SME.
  Windows feature flags depend on OS support. See
  [IsProcessorFeaturePresent](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-isprocessorfeaturepresent).
* Qualcomm lists 45 INT8 TOPS for [X Elite](https://www.qualcomm.com/laptops/products/snapdragon-x-elite).
  The tested [X2 Elite Extreme](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Snapdragon-X2-Elite-Product-Brief.pdf#page=3)
  has an 80 TOPS NPU and Adreno X2-90. Other SKUs can differ. The player
  checks the accelerator generation and driver instead of inferring
  capabilities from peak TOPS.
* The project recommends an NPU driver at least 30.0.140.0 on V73. The
  V81 enhancement overlay enables optional motion refinement at
  30.0.230.10000 or later. It requires ION and the local motion bundle.
  The profile falls back to native motion on an unknown or old driver.
* Output Auto requires V81, an Adreno adapter, display driver
  32.0.181.0 or later, D3D feature level 11 or later and FP16 texture,
  sampling and render-target support. The version floors are conservative
  project choices. A driver below a floor might support individual APIs.
  Current driver checks use the best matching registered class driver.
* Hybrid composition requires window capture, manual Native Async and
  compatible image options. r15 uses HDR and the unified 320 → 384 ladder.
  The [r20 player](R20_RELEASE.md) supports eligible SDR and HDR
  non-tiled single and paired grids on X2.
  Monitor capture, unsupported formats, foveation, X-Ray and image
  controls can select CPU composition. Exact-size opaque DXGI separately
  requires capture exclusion and an appropriate queue. A session can
  fall back even when Auto is available.
* On the tested X2 driver, BGRA8 and RGBA16F supported D3D11 sampling,
  rendering and typed unordered access. Hardware composition was advertised
  for both fullscreen and windowed output. The video processor advertised
  no frame-rate interpolation and the D3D12 video motion query returned
  no usable block size for NV12, P010, BGRA8 or RGBA16F. HexEn does not
  rely on video interpolation or guaranteed hardware plane assignment.

## Checking a machine

The enhancement session log includes `hardware` and `compatibility`.
The first records driver versions and CPU flags. The second records the
capability decisions. Check `htp_motion` for actual neural requests and
`hybrid` and `opaque_frames` for actual presentation. The standalone
frame generator uses its own timing report.

For a read-only local probe, use the
[video and CPU probe commands](R14_MOTION_AND_ACCELERATORS.md#reproduction).
A missing Windows feature flag can also mean that the current OS cannot
report it. Keep results with the matching driver version when comparing
different PCs.
