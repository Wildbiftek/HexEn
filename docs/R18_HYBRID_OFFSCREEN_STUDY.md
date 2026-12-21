# r18 Offscreen Hybrid GPU Study · Adreno X2-90 Autotuner, `dirty_skip`, and Generalization

> Machine-locked offscreen hardware evaluation on Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 (`driver 32.0.181.0`), Windows build `28000`, `2880x1800` 120 Hz HDR (`160 nits`, 10-bit), AC power (`QAIRT 2.53.0.261127`, `d3dcompiler_47.dll` FXC SM `5.0`). Live desktop WGC, DWM scanout, and PresentMon capture runs remain queued until the Windows session is unlocked.

## Summary & Decisions

1. **Baseline replay fix (`native/display_probe.cpp`)**: Added `#include "submission_window.hpp"` after `#include "effect_cadence.hpp"` before `namespace {` so `live_hybrid.hpp -> dx12_hybrid.hpp -> submission_window.hpp` no longer opens `namespace hexen` inside the anonymous namespace and shadows `::hexen`. Restored `python -m scripts.display_lab --replay` (`"status": "ok"`, `chart_fp16: true`, `passthrough_exact: true`, `rounded_proxy` `320/384` `0` diffs).
2. **Milestone 3 — SoC Autotuner Integration & Offscreen Adreno X2-90 A/B Study**: Integrated GPU/shader micro-benchmarking (`tests/hybrid_gpu_bench.cpp`, `scripts/hybrid_study.py`) into the existing `r17` SoC profiler (`scripts/soc_scope.py`, `scripts/tune_pipeline.py --screen-soc`, `tests/test_cooperative.py:test_hybrid_screen`).
   - **RETAIN**: `dirty_skip` (slot-versioned DX12 grid upload skipping via `Slot::grid_version`, `invalidate_grids()`, and `LiveHybrid::grid_version`). Under 4-shader `gpu_pulse` contention (`~78–80` dispatches/s), mean upload GPU time dropped `-58.2%` (`0.01980 -> 0.00827 ms`) and CPU pack/upload dropped `-50.8%` (`36.72 -> 18.06 us`) with `0.0` reconstruct error and `0` readback byte diffs.
   - **REJECT**: `min16float`, `fp32_relaxed`, `refine_hoist`, `refine_coarse_fine`, `uma_custom_wb`, and `dx11_dynamic` (see decision table below).
3. **Milestone 2 — Generalized Hybrid GPU (`1x_*` / `2x_*`, SDR `BGRA8`, `ImageTuning`, Split Wipe `1..4`)**: Removed the `2x_320_384` FP16-only restriction across `native/hybrid_shader.hpp`, `native/dx12_hybrid.hpp`, `native/live_hybrid.hpp`, `native/universal_teacher_engine.hpp` (`tune_edit_row`), `native/frame_pipeline.hpp`, and `native/universal_hexagon_overlay.cpp`. Verified offscreen at `2880x1800` across `2x_320_384` HDR, `1x_448` HDR, `1x_384` SDR `BGRA8`, and `2x_320_384` SDR `BGRA8`, including `tests/dx12_replay.cpp` and `tests/hybrid_gpu_bench.cpp --verify-m2`.

---

## Hardware Capabilities & Environment

Probed via `hybrid_gpu_bench.exe --caps` (`ID3D12Device::CheckFeatureSupport`):

| Capability / Tool | Measured Value | Implication |
| --- | --- | --- |
| `UMA` / `CacheCoherentUMA` | `true` / `true` | Shared physical memory; default DX12 heaps are cache-coherent |
| `TileBasedRenderer` | `true` | Adreno X2-90 tiled bin rendering |
| `MinPrecisionSupport` | `2` (`16-bit` supported) | Supported by adapter, but FXC `D3DCOMPILE_IEEE_STRICTNESS` rejects `min16float` (`error X4028`) |
| Default custom upload heap props | `CPUPageProperty=3` (`WRITE_BACK`), `MemoryPool=1` (`L0`) | Custom `WRITE_BACK` heaps duplicate default DX12 upload behavior (`uma_custom_wb` gave 0% gain) |
| Default custom readback heap props | `CPUPageProperty=3` (`WRITE_BACK`), `MemoryPool=1` (`L0`) | CPU proxy readback already sees write-back L0 |
| Shader compiler / SDKs | `d3dcompiler_47.dll` FXC SM `5.0`; `dxc.exe` & Vulkan SDK absent | SM 6.x (`fp16` native) and `r17` Vulkan producer trials require `dxc` / Vulkan SDK installation |

---

## Milestone 3 · Offscreen Adreno X2-90 Micro-Optimization Study

Adreno X2-90 DVFS clocks bounce during quiet single-process microbenchmarks (`reconstruct_p50 = 1.1563 ms` quiet vs `1.0049 ms` under load). To lock GPU clocks reliably without live DWM/game capture, `scripts/hybrid_study.py` pre-warms the GPU and runs mirrored forward/reverse rounds alongside a 4-shader `gpu_pulse.exe` background process (`~77.9–80.0` dispatches/s), then writes cached SoC decisions via `scripts/soc_scope.py` (`python -m scripts.tune_pipeline --screen-soc`).

- **Quiet pre-warmed SoC key**: `48c34440f624e6e29db142beed130beeb4bb942cda6444809631fe22664e171c` (`results/graphics/hybrid_1797872376455433200`)
- **Contended 4-shader SoC key**: `fa888ff03521db0d86e3dc61d1f5da1c2ef2c4f96565c062775662bc4f9021a5` (`results/graphics/hybrid_1797872421472485600`)

### Contended & Quiet Results (`2880x1800` `RGBA16F`, mirrored `r0`/`r1`, `warmup=12`, `iters=45`)

| Arm | Family | Contended Primary Metric | Quiet Primary Metric | Parity / Accuracy | Decision |
| --- | --- | --- | --- | --- | --- |
| `baseline` | control (DX12) | `rec p50 1.0049 ms` (`p95 1.0378`), `ref p50 0.0899 ms`, `up_mean 0.01980 ms`, `pack_mean 36.72 us` | `rec p50 1.1563 ms`, `ref p50 0.1127 ms`, `up_mean 0.01974 ms`, `pack_mean 35.24 us` | `err_max 0.0`, `flow 100.0%`, `rb_diffs 0` | Baseline |
| **`dirty_skip`** | `dx12_upload` | `up_mean 0.00827 ms` (`-58.2%`), `pack_mean 18.06 us` (`-50.8%`), `rec p50 1.0048 ms` | `up_mean 0.00746 ms` (`-62.2%`), `pack_mean 14.69 us` (`-58.3%`), `rec p50 1.0102 ms` | `err_max 0.0`, `flow 100.0%`, `rb_diffs 0` | **RETAIN** |
| `fp32_relaxed` | `reconstruct` | `rec p50 0.9897 ms` (`-1.5%`, `<5%`), `p95 1.0182 ms` | `rec p50 0.9917 ms` | `err_max 0.001953`, `mean 6.12e-8` | **REJECT** |
| `min16float` | `reconstruct` | `rec p50 0.9337 ms` (`-7.1%`), `p95 0.9745 ms` | `rec p50 0.9320 ms` | `err_max 0.005859` (`>0.004`), `mean 0.000188`; `X4028` w/ IEEE strictness | **REJECT** |
| `refine_hoist` | `refine` | `ref p50 0.0895 ms` (`-0.4%`, `<5%`) | `ref p50 0.0970 ms` | `err_max 0.0`, `flow 100.0%` | **REJECT** |
| `refine_coarse_fine` | `refine` | `ref p50 0.0401 ms` (`-0.050 ms` absolute) | `ref p50 0.0459 ms` | `err_max 0.46924` (`mean 0.00202`), `flow 93.45%` (`max_err 2.0`), regressed `display_lab --replay` | **REJECT** |
| `uma_custom_wb` | `dx12_uma` | `host_xfer p50 89.10 us` (`poll 47.75` + `pack 41.35`) vs `82.25 us` | `host_xfer p50 84.00 us` vs `76.40 us` | `err_max 0.0`, `rb_diffs 0` | **REJECT** |
| `dx11_baseline` | control (DX11) | `rec p50 0.9449 ms` (`p95 1.4708`), `up_mean 0.00094 ms`, `pack_mean 46.18 us` | `rec p50 0.9603 ms`, `up_p50 0.000729 ms` | `err_max 0.0`, `rb_diffs 0` | Control |
| `dx11_dynamic` | `dx11_upload` | `rec p50 0.9084 ms` (`p95 1.2704`), `up_p50 0.00102 ms` (`<5%`), `pack_p50 33.75 us` | `rec p50 0.8923 ms`, `up_p50 0.000703 ms` | `err_max 0.0`, `rb_diffs 0` | **REJECT** |

### Why `refine_coarse_fine` Was Rejected

Although coarse-then-fine motion search cut `refineMotion` by `~0.050 ms` on synthetic shifted frames, it reduced flow exact match to `93.45%` (`max_err = 2.0`), introduced `0.46924` periodic-grid error, and **regressed 3 of 3 differing `scripts.display_lab --replay` `extra_pans` trials** (`results/graphics/r18_coarse_fine_replay.json` vs `results/graphics/r18_step4_replay.json`, `refined_delayed.mean`):

| `extra_pans` Motion Trial | Baseline `refined_delayed.mean` | `refine_coarse_fine` `refined_delayed.mean` | Delta |
| --- | --- | --- | --- |
| `dx=0, dy=11` | `0.005218` | `0.005586` | `+7.0%` |
| `dx=9, dy=-4` | `0.006396` | `0.006539` | `+2.2%` |
| `dx=-15, dy=8` | `0.008443` | `0.008716` | `+3.2%` |

The temporary `refine_coarse_fine` hook was removed from `native/hybrid_shader.hpp`.

---

## Milestone 2 · Generalized Hybrid GPU Verification

### Architecture Changes
- **`native/hybrid_shader.hpp`**: Added `cbuffer GridView : register(b2)` (`grid1`, `grid2`, `splitX`, `splitMode`, `viewPad`) under `#ifdef HEXEN_LIVE` (keeping static `320x192` / `384x224` defaults for replay). Parameterized `proxy()`, `csProxy` (with bounds check), `refineMotion()` (`min(tile*16+8, grid2-7)` + clamp), `reconstruct()`, and `canMove()`. Added the `hdrMode == 0` SDR `BGRA8` reconstruction path, SDR HUD guard matching `OverlayPostView::apply_hud_guard_row()`, and early shader Split Wipe `1..4` with the 2px dark/cyan divider.
- **`native/dx12_hybrid.hpp`**: Parameterized `fmt`, `grid1_w/h`, `grid2_w/h`, `compact_w/h`, `flow_w/h`, and 256-byte-aligned pitches; added `GridView` root parameter `2` (shifting SRV/UAV tables to `3`/`4`); added dual output PSO (`output_pso` aliased to `pso` for `RGBA16F` or separate `B8G8R8A8_UNORM` PSO for SDR backbuffers); promoted `dirty_skip` (`Slot::grid_version`, `invalidate_grids()`, `write_upload_grid()`).
- **`native/universal_teacher_engine.hpp` & `native/live_hybrid.hpp`**: Exposed `UniversalTeacherEngine::tune_edit_row()` so `LiveHybrid::finish()` applies `ImageTuning` on the tiny neural grid before upload (`dirty_skip` compares both grid identity and tuning/temporal generation), parameterized `LiveHybrid` layout + `matches_layout()` + dual-arg `poll()`.
- **`native/universal_hexagon_overlay.cpp` & `native/frame_pipeline.hpp`**: Enabled DX12/DX11 Hybrid on HDR `RGBA16F` and SDR `BGRA8` opaque swapchains for any non-tiled `1x_*` / `2x_*` preset with `g2_w % 8 == 0` and `split_mode 0..4`.

### Offscreen `2880x1800` Parity & GPU Timing (`hybrid_gpu_bench.exe --verify-m2`, `warmup=12`, `iters=45`)

| Case | Format | Compact Readback (B) | Proxy Parity Max | Plain+HUD Parity (`split_raw/div=0`) | ImageTuning Parity | GPU `proxy_gfx / cs` p50 (ms) | GPU `rec` p50 (ms) | Total GPU p50 / p95 (ms) | CPU `poll_unpack` p50 (us) |
| --- | --- | ---: | ---: | --- | --- | --- | ---: | --- | ---: |
| `2x_320_384_hdr` | `RGBA16F` | `1,277,952` | `0.0` | `max 0.00684`, `mean 0.000189` (`0`/`0`) | `max 0.00684`, `mean 0.000206` | `0.534 / 0.578` | `1.807` | `2.413 / 4.177` | `35.3` |
| `1x_448_hdr` | `RGBA16F` | `917,504` | `0.0` | `max 0.00488`, `mean 0.000188` (`0`/`0`) | `max 0.00586`, `mean 0.000204` | `0.216 / 0.270` | `1.268` | `1.513 / 1.829` | `24.2` |
| `1x_384_sdr` | `BGRA8` | `688,128` | `0.000486` | `max_u8 1`, `97.85%` exact, `100% <=1` (`0`/`0`) | `max_u8 1`, `97.62%` exact, `100% <=1` | `0.082 / 0.131` | `0.848` | `0.987 / 1.119` | `17.5` |
| `2x_320_384_sdr` | `BGRA8` | `1,277,952` | `0.000486` | `max_u8 1`, `97.85%` exact, `100% <=1` (`0`/`0`) | `max_u8 1`, `97.62%` exact, `100% <=1` | `0.138 / 0.193` | `0.837` | `1.043 / 1.120` | `28.5` |

All Split Wipe `1` (50%) and `4` (Cursor at `x=911`) checks reported `split_raw_diffs = 0` and `split_div_diffs = 0` across all four configurations. In `tests/dx12_replay.cpp`, `1x_448` HDR (compute + split 1, graphics + split 4), `1x_384` SDR `BGRA8` (compute + split 1), `2x_320_384` SDR `BGRA8` (graphics + split 4), zero-edit identity, and `dirty_skip` slot reuse all passed.

---

## Measured Hexagon V81 NPU Bundle Latencies (Post-Commit)

After committing the verified changes locally (`bd421f2`), both local unified NPU bundles were benchmarked on Hexagon V81 with `teacher_v35_unified_bench.exe --bench-multi 10` (`QAIRT 2.53.0.261127` with `QAIRT_SDK_ROOT` + `ADSP_LIBRARY_PATH` set to `lib/hexagon-v81/unsigned`, matching `sdk_htp_environment`; bare shells without `ADSP_LIBRARY_PATH` fail `openSessionForPriority` with `0x80000406`). Both bundles initialized with `zero_copy_ion=YES`:

| Bundle (`models/`) | Size / Load | Graph / Chain | NPU Median (ms) | NPU p95 (ms) | Spill (MB) | Offscreen `2880x1800` GPU p50 Pair |
| --- | --- | --- | ---: | ---: | ---: | --- |
| `dlss5_presetb_unified` | `363.5 MB` / `1316.9 ms` | `g_320` | `6.366` | `6.388` | `0.000` | — |
| `dlss5_presetb_unified` | — | `g_384` (`1x_384`) | `8.847` | `8.917` | `5.000` | `+ 0.987 ms` (SDR) |
| `dlss5_presetb_unified` | — | `g_448` (`1x_448`) | `10.586` | `10.821` | `16.875` | `+ 1.513 ms` (HDR) |
| `dlss5_presetb_unified` | — | `g_512` | `14.061` | `14.143` | `13.562` | — |
| `dlss5_presetb_unified` | — | `g_640` | `21.483` | `21.734` | `28.312` | — |
| `dlss5_presetb_unified` | — | `Chain g_320->g_384` (`p1+p2`) | `15.224` (`6.427+8.785`) | — | — | `+ 2.413 ms` (HDR) / `+ 1.043 ms` (SDR) |
| `dlss5_preseta_unified` | `610.9 MB` / `2774.0 ms` | `g_320` | `21.011` | `21.095` | `10.938` | — |
| `dlss5_preseta_unified` | — | `g_384` | `29.284` | `29.383` | `5.500` | — |
| `dlss5_preseta_unified` | — | `g_448` (`1x_448`) | `35.956` | `36.131` | `7.938` | `+ 1.513 ms` (HDR) |
| `dlss5_preseta_unified` | — | `g_512` | `47.461` | `47.868` | `14.500` | — |
| `dlss5_preseta_unified` | — | `g_640` (7 stages) | `78.663` | `79.219` | `0.000` | — |
| `dlss5_preseta_unified` | — | `Chain g_320->g_384` (`p1+p2`) | `50.532` (`21.151+29.467`) | — | — | `+ 2.413 ms` (HDR) / `+ 1.043 ms` (SDR) |

Additional Preset B chains measured in the same run: `g_320->g_320 = 12.628 ms`, `g_384->g_384 = 17.428 ms`, `g_384->g_512 = 22.863 ms`, `g_512->g_512 = 28.263 ms`, `g_384->g_640 = 30.531 ms`, `g_512->g_640 = 36.164 ms`. Preset A additional chains: `g_320->g_320 = 42.229 ms`, `g_384->g_384 = 58.467 ms`, `g_384->g_512 = 76.211 ms`, `g_512->g_512 = 94.096 ms`, `g_384->g_640 = 108.117 ms`, `g_512->g_640 = 126.347 ms`.

---

## Offscreen Verification Summary

Commands run and observed passing in `HexEn`:
- `.\.venv\Scripts\python.exe -B -m unittest discover -s tests -v`: `Ran 483 tests in 58.383s, OK (skipped=15)` (includes `tests/test_cooperative.py:test_hybrid_screen`).
- `.\.venv\Scripts\python.exe -B -m scripts.graphics_lab --panel`: all 6 checks exit `0` (`video_caps_probe 0`, `frame_pipeline 0`, `cooperative 0`, `starvation_replay 0`, `dx12_replay 0`, `panel_layout 0`).
- `.\.venv\Scripts\python.exe -B -m scripts.display_lab --replay`: exit `0`, `"status": "ok"`, `chart_fp16: true`, `passthrough_exact: true`, `rounded_proxy` `320/384` `0` diffs.
- `.\.venv\Scripts\python.exe -B -m scripts.run_universal_overlay --build-only`: exit `0`.
- `.\.venv\Scripts\python.exe -B -m scripts.verify_project_health`: all checks PASS (hygiene, dependencies, PE32+ calibration, V3.6 equivalence, local models).

---

## Unlocked-Desktop Confirmation Checklist

Run these once the Windows desktop session is unlocked (DWM, WGC, PresentMon, and interactive swapchain paths cannot be tested while locked):

1. **Live WGC + Hybrid DX12/DX11 smoke (`graphics_lab`)**:
   ```powershell
   .\.venv\Scripts\python.exe -B -m scripts.graphics_lab --panel --wgc
   ```
2. **Paired DX11 synthetic game pacing for Auto Hybrid (`1x_448` HDR and `1x_384` SDR)**:
   Note: `scripts/pace_dx11.py` line 484 guards explicit `--hybrid` (`--compositors hybrid`) to `--preset 2x_320_384`, whereas `auto-dx12` (`--presentation dx12`) and `auto-sdr` (`--hdr off`) work across any preset:
   ```powershell
   .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 1x_448 --compositors auto-dx12 cpu --seconds 15 --rounds 2
   .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 1x_384 --compositors auto-sdr cpu --seconds 15 --rounds 2
   .\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 2x_320_384 --compositors hybrid fallback cpu --shader-pulse 4 --seconds 15 --rounds 2
   ```
   *(Re-check `r17` DX11 `bandwidth-fine` in the same unlocked session.)*
3. **Interactive overlay live checks (`Win+Alt+B`, presets, Split Wipe, ImageTuning)**:
   - Toggle Windows HDR (`Win+Alt+B`) live with `universal_hexagon_overlay.exe` running and verify smooth swapchain rebuild between HDR `RGBA16F` and SDR `BGRA8`.
   - Cycle presets (`1x_448`, `1x_384`, `2x_320_384`), Split Wipe modes `1..4`, Split Wipe `5` (Loupe fallback/cursor), and `ImageTuning` sliders (`Lighting`, `Color`, `Detail`, `Highlights`).
4. **Optional Vulkan `r17` check**: Install the Vulkan SDK cleanly if needed, then pass `--vulkan-include <VULKAN_SDK>\Include` to `scripts.graphics_lab` / `scripts.pace_dx11` to verify `vk-async-one` alongside `dirty_skip`.
