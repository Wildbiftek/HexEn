# HexEn r43 · Clear Air

[Download r43 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270102-r43) · [Keep r42 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270101-r42)

```text
  // HEXEN GRAND PRIX R43 · CLEAR AIR     [NATIVE 69ba51d + DEFAULT 89c0c12 | 72/72 6-BLK VALID]
  ─────────────────────────────────────────────────────────────────────────────────────────────
   CLEAR AIR  [KCD2  ] ████████████  PIC DELAY -8.82ms UNI / -8.60ms FOV | +1.9 FPS | 9/9 PASS
   CLEAR AIR  [UE5   ] ████████████  PIC DELAY -4.46ms FOV / -4.32ms UNI | cAge95 -17ms | 0 REG
   ZERO-COPY  [DXGI  ] ████████████  VULKAN -> DXGI FLIP_DISCARD | 99.5% IFLIP | FULL UBWC HDR+SDR
   TRUE GATE  [PIC   ] ████████████  SOURCE -> ON-SCREEN PICTURE DELAY NOW MANDATORY IN GATE
   IDLE GATE  [FULL  ] ████████████  811/811 REPO TESTS | SELFCHECK 0.0 HDR+SDR | 0 FAULTS
  ─────────────────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (8x8 ON) | Windows Vulkan: --vk-win-presenter dxgi DEFAULT ON!
   Opt-out: --vk-win-presenter vkswapchain / --no-vk-win-presenter (Android/Linux 100% native)
```

**r42 caught Qualcomm's Windows `vkQueuePresentKHR` WSI tax in the speed trap. r43 pulls out of dirty air and onto the clean racing line — bypassing `VkSwapchainKHR` on Windows to render Vulkan 1.4 Apex straight into zero-copy DXGI Flip-Model scanout buffers at 99.5% Independent Flip, slashing picture delay by up to 8.8 ms and handing *Kingdom Come: Deliverance II* nearly +2 extra game FPS for free.**

Every racing engineer knows the rule: you can tune the engine all night, but if you're stuck behind dirty WSI traffic at pit exit, the picture still arrives late. In **r43 · Clear Air**, we put **true source-to-on-screen picture delay** directly into our mandatory release gate, audited Late Apex under the harsh light of glass-to-glass latency, ran a full Adreno X2-90 Windows presenter bakeoff, and shipped **zero-copy `--vk-win-presenter dxgi` as the new Windows Vulkan default** (with `--vk-win-presenter vkswapchain` / `--no-vk-win-presenter` opt-outs and automatic fallback; Android & Linux compile zero Windows presenter code):

1. **Zero-Copy Windows DXGI Flip-Model Presenter for Vulkan (`--vk-win-presenter dxgi`, Default ON on Windows — `69ba51d`, `89c0c12`):**
   - **Surprise Adreno X2-90 silicon discovery:** `ID3D12Device::CreateSharedHandle` on DXGI `FLIP_DISCARD` `GetBuffer(i)` returns `S_OK`, letting Vulkan 1.4 Apex import all 3 DXGI backbuffers via `VK_KHR_external_memory_win32` and render `vk_apex_reconstruct.frag` **directly into scanout memory with zero copies, zero extra threads, and zero `Presentation.h` SDK dependencies**. Synchronization runs through a shared `ID3D12Fence` → `presentQueue->Wait` + `Present1(1, 0)` with zero GPU command lists queued on the DXGI present queue and native `GetFrameLatencyWaitableObject()` depth-2 pacing matching `fifo_wait2` and Late Apex `wsiPaced`.
   - **Critical Adreno SDR UBWC trap caught & solved:** Importing `B8G8R8A8_UNORM` into Vulkan silently drops UBWC (`20,736,000 B` vs D3D's `20,918,272 B`) while `VkImageCompressionPropertiesEXT` reports `flags=0`, causing D3D/DWM readback to display solid black `(0,0,0,0)` (`0/9` FAIL). Switching SDR to **`R8G8B8A8_UNORM`** (`20,918,272 B`, `9/9` PASS) alongside HDR **`R16G16B16A16_SFLOAT`** (`41,836,544 B`, `10/10` PASS) preserves full Adreno UBWC (`0.0` max error in `--verify-vk-selfcheck` on both HDR and SDR).
   - **6-block live AC results (`vk_dxgi` vs `vk_sc`, frozen `69ba51d`, 95% CI):**
     - ***KCD II* Uniform `1x_640` (`9/9 PRIMARY PASS`):** Picture delay **`45.76 → 36.95 ms` (`-8.82 [-11.39, -6.25]` ms)**, p95 `-13.82 ms`, `cAge95 -11.36 ms`, **`+1.91` game FPS** (`43.06 → 44.97`), **`+1.27` disp FPS**, `-0.032` J/disp.
     - ***KCD II* Foveated `1x_512` (`9/9 PRIMARY PASS`):** Picture delay **`40.87 → 32.27 ms` (`-8.60 [-10.08, -7.12]` ms)**, p95 `-15.17 ms`, `cAge95 -13.29 ms`, **`+1.94` game FPS** (`44.84 → 46.78`), **`+2.19` disp FPS**, `+1.48/s` fresh, `-0.056` J/disp — and **0 regressions vs DX12 Overlap** (beating DX12 on game FPS `+2.31`, disp FPS `+1.55`, fresh/s `+3.13/s`, and J/disp `-0.046` while staying inside the `3 ms` picture-delay limit at `+1.57 [+0.79, +2.35]` ms!).
     - ***Clair Obscur* Foveated `1x_512` (`9/9 PRIMARY PASS`):** Picture delay **`49.17 → 44.71 ms` (`-4.46 [-5.96, -2.96]` ms)**, `+0.21` game FPS, `+0.32/s` fresh, `e2pm` median `0.80 → 0.02 ms` (`>10 ms` tail `8.4% → 1.9%`), beating DX12 Overlap on **7 of 9 primary metrics** (including `cAge95 -37.59 ms`).
     - ***Clair Obscur* Uniform `1x_640` (`0 regressions`, 8/9 PASS, 1 INCONCLUSIVE):** Picture delay **`52.80 → 48.48 ms` (`-4.32 [-5.64, -2.99]` ms)**, **`cAge95 -17.35 [-28.95, -5.75]` ms**, `+0.22` game FPS, `+0.12` disp FPS, `+0.34/s` fresh (submit-side `age_p95` INCONCLUSIVE from bimodal Late Apex cluster variance).
   - **Automatic safety fallbacks:** Automatically falls back to `vkswapchain` whenever `--vk-framewarp` is active (unless `--vk-win-presenter dxgi` is forced, which cleanly disables `--vk-framewarp`) or if DXGI/DComp interop is unavailable. Verified live on Alt+Tab (`0` faults), `WDA_EXCLUDEFROMCAPTURE` (`0` opaque fallbacks), and 3 sequential live window resizes (`0` faults).

2. **True Source-to-On-Screen Picture Delay in the Gate & r41/r42 Audit (`1390d72`):**
   - Added signed `source_to_pickup_ms` (`t_frame0 − captured_source_ms`) to `frame_stage_split` on both Vulkan and DX12 (Async & Sync) and promoted `picture_delay_mean_ms` (`≤ 3.0 ms`) and `picture_delay_p95_ms` (`≤ 5.0 ms`) to mandatory primary gate checks in `scripts/bench_stats.py` & `scripts/display_confirm.py`.
   - Proved pre-pickup delay is negligible/small on both backends (`-2.5 to -0.2 ms` in *Clair Obscur*, `+0.5 to +2.8 ms` in *KCD II*), re-scored published r41/r42 runs, and updated r41/r42 docs honestly on partial Late Apex wait absorption (`~55–70%`, `~20%` Pure Vulkan), `real_ptd_p95` wait-shifting, and default uniform `1x_640`.

3. **Late Apex Forensics & Honest Rejection of CPU Capture Marker (`74b9f38`) — Setting Up r44's GPU-Side Late Latch:**
   - Audited short-queue (`s2g < 10 ms`) predictors (`AUC ≤ 0.66` in both games), swept `--vk-late-apex-budget-ms` (`off / 8 / 12 / 16 / 28 ms`), and tested an opt-in graphics-queue capture marker (`--vk-late-apex-marker`) plus whole-path net-cost guard (`--vk-late-apex-net-guard`).
   - **Why no CPU-side wait replaced r42's Late Apex:** Smaller caps miss *Clair*'s tightly clustered NPU window or sit on a timeout cliff (`16 ms`: `fresh -3.8/s`, `pic +5.7 ms`), and a 0-CB timeline-signal marker exits early (`83–84%`) without queuing behind the external D3D12 game while regressing `gap95 +5.13 / +10.45 ms`. Both flags stay opt-in OFF and r42 Late Apex defaults stay unchanged.
   - **Clear r44 target quantified:** Step 5c stage splits show Late Apex's pre-submit CPU wait is now the single largest remaining picture-delay gap to DX12 in *Clair Obscur* (`+11.4 / +13.1 ms` net `c2s+s2g`), while shadow telemetry confirms a **GPU-side late latch** (`0 ms` CPU wait) qualifies on **`56.7%` Uniform / `53.9%` Foveated** of frames (`≥ 2 ms` margin).
   - **`Auto → DX12 Overlap` stays the Windows default:** Vulkan still trails DX12 on picture delay in *Clair Obscur* (due to Late Apex's CPU wait) and *KCD II* Uniform (`+4.32 ms` from synchronous `dx12_wait` + residual `8–13%` cross-API `e2pm` tail).

---

## Live AC Scoreboard (`69ba51d` ≡ `89c0c12` default `dxgi`, `6×30 s` Mirrored, `2880×1800` HDR 120 Hz, AC, PresentMon)

Full per-arm breakdowns, paired 95% CIs, Step 2 sweeps/predictors, Step 3 presenter probe bakeoff, Step 5c stage splits, and every `REGRESSED` / `INCONCLUSIVE` / skipped check disclosure live in [R43_VALIDATION_AND_FINDINGS.md](R43_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r43_kcd2_summary.json](benchmarks/r43_kcd2_summary.json), [r43_clair_summary.json](benchmarks/r43_clair_summary.json), [r43_step3_presenter_probe_summary.json](benchmarks/r43_step3_presenter_probe_summary.json)).

| Game & Mode (`N=6`) | Path | Game FPS | Disp FPS | Fresh/s | Pic Delay (mean / p95) | `cAge50 / cAge95` | `gap95` | `e2pm` (`>10%`) | J / disp | Paired Gate vs `vk_sc` |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| ***KCD II*** `1x_640` Uni | `vk_sc` (r42 WSI) | `43.06` | `42.46` | `32.24` | `45.76 / 90.6 ms` | `86.0 / 134.6 ms` | `42.0 ms` | `9.15` (`21.6%`) | `1.253` | Baseline |
| ***KCD II*** `1x_640` Uni | **Vulkan r43 (`dxgi`)** | **`44.97`** | **`43.73`** | `32.96` | **`36.95 / 76.7 ms`** | **`77.3 / 123.3 ms`** | `42.7 ms` | **`3.92` (`13.3%`)** | **`1.221`** | **`9/9 PASS` (`pic -8.82 ms`)** |
| ***KCD II*** `1x_640` Uni | DX12 Overlap | `43.99` | `43.95` | `33.53` | `32.62 / 65.5 ms` | `81.8 / 120.7 ms` | `39.9 ms` | `0.39` (`0.0%`) | `1.218` | Control (`Auto` default) |
| ***KCD II*** `1x_512` Fov | `vk_sc` (r42 WSI) | `44.84` | `44.27` | `34.71` | `40.87 / 83.6 ms` | `68.5 / 120.0 ms` | `40.5 ms` | `8.80` (`22.3%`) | `1.138` | Baseline |
| ***KCD II*** `1x_512` Fov | **Vulkan r43 (`dxgi`)** | **`46.78`** | **`46.47`** | **`36.19`** | **`32.27 / 68.5 ms`** | **`62.4 / 106.7 ms`** | `39.8 ms` | **`2.54` (`8.4%`)** | **`1.082`** | **`9/9 PASS` (`pic -8.60 ms`, `0` reg vs DX12!)** |
| ***KCD II*** `1x_512` Fov | DX12 Overlap | `44.47` | `44.92` | `33.06` | `30.70 / 64.0 ms` | `66.6 / 106.1 ms` | `37.5 ms` | `0.30` (`0.0%`) | `1.128` | Control (`Auto` default) |
| ***Clair Obscur*** `1x_640` Uni | `vk_sc` (r42 WSI) | `23.26` | `23.90` | `22.41` | `52.80 / 92.1 ms` | `48.3 / 124.3 ms` | `54.0 ms` | `4.16` (`6.2%`) | `1.965` | Baseline |
| ***Clair Obscur*** `1x_640` Uni | **Vulkan r43 (`dxgi`)** | **`23.48`** | **`24.01`** | **`22.75`** | **`48.48 / 87.8 ms`** | **`46.2 / 107.0 ms`** | `54.1 ms` | **`1.09` (`2.0%`)** | **`1.959`** | **`0` reg (`pic -4.32`, `cAge95 -17.4`, `age95` INCONC)** |
| ***Clair Obscur*** `1x_640` Uni | DX12 Overlap | `22.32` | `23.85` | `21.35` | `36.23 / 75.4 ms` | `79.8 / 131.1 ms` | `53.2 ms` | `0.27` (`0.1%`) | `1.990` | Control (`Auto` default) |
| ***Clair Obscur*** `1x_512` Fov | `vk_sc` (r42 WSI) | `23.52` | `24.21` | `22.91` | `49.17 / 86.5 ms` | `46.8 / 102.3 ms` | `51.6 ms` | `4.05` (`8.4%`) | `1.889` | Baseline |
| ***Clair Obscur*** `1x_512` Fov | **Vulkan r43 (`dxgi`)** | **`23.72`** | **`24.32`** | **`23.23`** | **`44.71 / 82.2 ms`** | **`43.6 / 90.4 ms`** | **`51.8 ms`** | **`1.05` (`1.9%`)** | **`1.878`** | **`9/9 PASS` (`pic -4.46 ms`, beats DX12 7/9!)** |
| ***Clair Obscur*** `1x_512` Fov | DX12 Overlap | `22.29` | `23.91` | `21.89` | `35.94 / 78.0 ms` | `76.7 / 128.0 ms` | `53.2 ms` | `0.28` (`0.1%`) | `1.919` | Control (`Auto` default) |

---

## Verified Build & Idle-GPU Test Gate (`69ba51d` + Default-ON `89c0c12`)

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Shipping Defaults:**
  - `Auto → DX12 Overlap` (`--dx12-flow-8x8` ON, `--dx12-early-pickup` ON, `--dx12-inline-gpu-step` ON, `--dx12-foveate-area` ON, `--dx12-discard` OFF), `1x_640` uniform preset (Foveated NR stays OFF by default).
  - **Vulkan 1.4 Apex:** **`--vk-win-presenter dxgi` DEFAULT ON on Windows** (`--vk-win-presenter vkswapchain` / `--no-vk-win-presenter` opt-outs; automatic fallback on `--vk-framewarp` or unsupported driver; Android/Linux 100% native `VkSwapchainKHR`), `--vk-late-apex deferred` ON, `--vk-flow-8x8` ON, `--vk-inline-gpu-step` ON, `--vk-dx12-input auto` (separable proxy + `6 ms` wait; `--vk-dx12-input off` for Pure Vulkan), `--vk-pace-before-capture auto`, `--foveate-area` ON, `fifo_wait2`; opt-in diagnostics `--vk-late-apex-marker` OFF, `--vk-late-apex-net-guard` OFF, `--vk-draw-complete-watch` OFF, `--vk-overlap-select-dx12` OFF, `--vk-draw-pace` OFF.
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Idle-GPU Gate:** **`811/811`** full repo `unittest` PASS (`skipped=17`, `0` failures, including all 9 standalone Vulkan C++/Adreno hardware suites with `-ldcomp`), `--verify-vk-selfcheck` PASS (`dxgi_win_presenter_check.passed=true`, HDR `0.0` / SDR `0.0`, Framewarp fallback `vkswapchain`), `3/3` live default-ON / opt-out / Framewarp desktop smoke checks PASS, live Alt+Tab + `WDA_EXCLUDEFROMCAPTURE` + 3× live window resize PASS, and `scripts/verify_project_health.py` **ALL PASS**. *(Honest disclosures: 30-minute leak soak and live `Win+Alt+B` HDR toggle were not run; `VK_LAYER_KHRONOS_validation` is not installed on this ARM64 host.)*
- **Compatibility:** Existing `models/` bundles from r14–r42 drop straight in with **no reconversion required**.
