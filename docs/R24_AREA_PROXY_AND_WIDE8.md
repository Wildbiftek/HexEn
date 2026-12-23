# r24 · DX12 Area-Averaged Proxy (Promoted Default on Overlap) & Opt-In Wide `±8` `refineMotion`

Hardware implementation and verification on Snapdragon X2 Elite Extreme (`X2E94100`, `Qualcomm(R) Adreno(TM) X2-90 GPU` + Hexagon V81 NPU, Windows 11 ARM64 build `28000`, `2880×1800` `120 Hz`, AC power).

- **Promotion Decision:** Following offscreen + Hexagon V81 + live Clair Obscur verification, **Candidate B (`dx12_area_proxy`) is now promoted to the default on DX12 Overlap** (`default_area_proxy = (st.release_overlap || all_slot_waits) && !resolve_compute` in [universal_hexagon_overlay.cpp](../native/universal_hexagon_overlay.cpp); pass `--no-dx12-area-proxy` / `dx12-direct-clock-4tap-overlap` for the 4-tap regression control). **`--dx12-wide-refine` (`±8`) and `--dx12-discard` remain opt-in (`false` by default)**, and HexEn remains external-overlay (not pursuing in-game Step `5b`).
- Offscreen measurements below were collected directly on Adreno X2-90 (`dx12_replay.exe`, `area_proxy_shootout.exe`, `hybrid_gpu_bench.exe`) and Hexagon V81 (`cand_b_hexagon_check.json`); unlocked-desktop synthetic blending (`display_lab`) and live Clair Obscur (`pace_game.py` Runs 1–5) measurements are recorded in Section 6.

---

## 1. Area-Proxy Architecture & Adreno X2-90 Shootout (`2880×1800` RGBA16F HDR)

Replacing shipping 4-tap `proxy()` with a naive single-pass `image.Load` `[loop]` over full `2880×1800` cells measured **`9.49 ms` p50 uncontended** on Adreno X2-90 because `8×8` compute threads reading ~8 texels apart lost L1/SLC coalescing across ~85 loop iterations.

Two coalesced alternatives were benchmarked in a 2-round mirrored shootout (`warmup = 15`, `iters = 60` per round, uncontended and under 4-shader `gpu_pulse` contention, [contended_shootout.json](../results/graphics/r24_area_wide8_bench/contended_shootout.json)):

| Shootout Variant | Uncontended p50 r0 / r1 (ms) | Uncontended p95 r0 / r1 (ms) | Contended p50 r0 / r1 (ms) | Contended p95 r0 / r1 (ms) | Grating Variance | Max Abs Err vs 1-px Ref |
|---|---:|---:|---:|---:|---:|---:|
| `baseline_4tap` (shipping 4-tap `proxy()`) | `0.8535` / `0.3263` | `1.1097` / `0.3431` | `0.3282` / `0.4424` | `31.4905` / `15.3926` | `2432.38` | `0.55759` |
| `cand_a` (Wave64 coalesced) | `2.1194` / `1.3996` | `3.3056` / `1.6135` | `1.4011` / `1.4133` | `44.2377` / `44.0671` | `0.0469` | `0.00050` |
| **`cand_b` (2-pass `csAreaMid` + `areaProxy`)** | **`0.3168` / `0.3169`** | **`0.3194` / `0.3283`** | **`0.3166` / `0.3186`** | `18.5462` / `41.0262` | **`0.0`** | `0.05054` |

**Why Candidate B won:**
1. **Pass 1 (`csAreaMid` in [hybrid_shader.hpp](../native/hybrid_shader.hpp)):** Downsamples the `W×H` cropped source into an L2-resident `ceil(W/4)×ceil(H/4)` (`720×450` at `2880×1800`) `R16G16B16A16_FLOAT` intermediate (`s.mid`, UAV `u2` -> SRV `t5`). Interior `4×4` blocks use 4 coalesced hardware bilinear `SampleLevel` taps with static `CLAMP` sampler `s0` (exact unweighted `1/16` average of each `4×4` block); partial `<4` edge blocks fall back to `[loop]` `image.Load`.
2. **Pass 2 (`areaProxy()` / `csProxy()`):** Integrates exact overlap weights `[aF, bF)` over the ~`3×3` `mid` footprint into `s.compact` (`320×192` + `384×224`).
3. Both queues share `dispatch_area_proxy()` in [dx12_hybrid.hpp](../native/dx12_hybrid.hpp) (`COMPUTE` uses `COMMON <-> UAV <-> NON_PIXEL_SHADER_RESOURCE <-> COMMON`; Direct single-list `!split_proxy` transitions `s.current_input` and `s.compact` to `PIXEL_SHADER_RESOURCE` for `reconstruct()` and back to `COMMON` before `Close()`).

---

## 2. Hexagon V81 Preset B Verification

Measured on real Hexagon V81 NPU (`2x_320_384` Preset B, [cand_b_hexagon_check.json](../results/graphics/r24_area_wide8_bench/cand_b_hexagon_check.json)):

- **Sub-pixel post-alignment edit flicker reduction (8 frames at `2880×1800`, Candidate B vs 4-tap):**
  - `fine_texture_subpx`: `0.010252 -> 0.005232` (**`-48.97%`**)
  - `outdoor_fine_pan`: `0.007077 -> 0.004727` (**`-33.21%`**)
- **Sudden reversal recovery (`rev_60fps_a1`, `realign_replay.exe`):**
  - `turn_x = 100.0`: **`68.76%`** edge benefit (`65.54%` whole frame, `58.43%` HUD; up from `24.00%` baseline)
  - `turn_x = 103.0`: `76.82%` edge (`73.18%` whole, `64.91%` HUD)
  - `turn_x = 106.0`: `73.82%` edge (`72.44%` whole, `64.15%` HUD)
  - `turn_x = 110.0`: `55.44%` edge (`56.04%` whole, `47.46%` HUD)

---

## 3. Correctness & Parity (`dx12_replay.exe`)

Compiled and ran [dx12_replay.cpp](../tests/dx12_replay.cpp) (`results/graphics/r24_area_wide8_bench/dx12_replay.exe`, exit `0`):
- **All existing replay variants:** passed (direct, isolated, compute proxy, compute resolve, grid ring, host grid, discard, UMA+grid+resolve, and all `1x`/`2x` HDR/SDR splits).
- **`area_proxy check` (crop `801×511` at `(17, 13)`, HDR + WCG + Nyquist grating + BGRA8 SDR + UMA+Area):**
  `max_hdr_err=0.000889`, `max_sdr_err=0.000977`, `cs_gfx_diffs=0`, `uma_diffs=0`, `var_ratio=0.0000`.
- **`area_dir_full check` (Direct-only non-split `Dx12Hybrid` with `cs=nullptr`, full swapchain frame at `(17, 13)`):**
  `cs_dir_diffs=0`, `nonfin=0`.
- **`wide8 check` (`HEXEN_WIDE_REFINE` hoisted `±8` `refineMotion`, `+6`-cell pan shift):**
  `nz_flow=37`, `mae_ship=0.002963`, `mae_wide=0.002174`, `flow_diffs=0`, `pix_diffs=0` (exact zero-diff parity between hoisted `float3 now[9]` and unhoisted reference).

---

## 4. Mirrored `2880×1800` RGBA16F HDR Benchmarks (`hybrid_gpu_bench.exe`)

Measured in [summary.json](../results/graphics/r24_area_wide8_bench/summary.json) (`warmup = 12`, `iters = 60`, `2` mirrored rounds; `X2E94100`, OS build `28000`, `120 Hz`, AC power). Every arm in both suites recorded **`max_zero_edit_identity_diffs = 0`**, **`max_nonfinite_count = 0`**, **`max_readback_diff_bytes = 0`**, **`reconstruct_max_abs_err = 0.0`**, and **`flow_exact_match_pct_min = 100.0%`**.

### Uncontended (`p50_mean` / `p95_mean` in ms, plus `[r0, r1]`)

| Arm | `proxy_compute_ms` | `proxy_gfx_ms` | `refine_motion_ms` | `reconstruct_ms` | `upload_ms` | `total_gpu_ms` |
|---|---|---|---|---|---|---|
| `baseline` | `0.4179 / 0.4465` (`[0.4242, 0.4115]` / `[0.4682, 0.4249]`) | `0.3617 / 0.3912` (`[0.3671, 0.3563]` / `[0.4104, 0.3720]`) | `0.1047 / 0.1242` | `1.1191 / 1.2774` | `0.0185 / 0.0218` | `1.6329 / 1.8568` (`[1.7466, 1.5193]` / `[2.1256, 1.5880]`) |
| `dx12_area_proxy` | **`0.3260 / 0.3547`** (`[0.3258, 0.3262]` / `[0.3651, 0.3443]`) | **`0.2796 / 0.3056`** (`[0.2813, 0.2780]` / `[0.3176, 0.2936]`) | `0.0896 / 0.1133` | `1.0134 / 1.1829` | `0.0183 / 0.0204` | **`1.4412 / 1.6628`** (`[1.4391, 1.4432]` / `[1.7338, 1.5918]`) |
| `dx12_wide8` | `0.4115 / 0.4514` (`[0.4120, 0.4109]` / `[0.4711, 0.4316]`) | `0.3569 / 0.3893` (`[0.3569, 0.3569]` / `[0.3859, 0.3927]`) | `0.2945 / 0.4013` | `1.0137 / 1.2450` | `0.0181 / 0.0214` | `1.7302 / 2.0862` (`[1.7363, 1.7240]` / `[2.0879, 2.0845]`) |
| `dx12_area_wide8` | **`0.3303 / 0.3471`** (`[0.3341, 0.3266]` / `[0.3497, 0.3445]`) | **`0.2774 / 0.2970`** (`[0.2811, 0.2737]` / `[0.3057, 0.2884]`) | `0.3072 / 0.3360` | `1.0427 / 1.1079` | `0.0177 / 0.0194` | `1.6901 / 1.8074` (`[1.7283, 1.6519]` / `[1.8674, 1.7474]`) |

### Contended (4-shader `gpu_pulse` at `77.9–80.4` dispatches/s; `p50_mean` / `p95_mean` in ms)

| Arm | `proxy_compute_ms` | `proxy_gfx_ms` | `refine_motion_ms` | `reconstruct_ms` | `total_gpu_ms` | Pulse (r0 / r1 /s) |
|---|---|---|---|---|---|---|
| `baseline` | `3.7182 / 27.1886` (`[1.1470, 6.2894]` / `[38.5250, 15.8522]`) | `0.3632 / 0.3869` | `0.0898 / 0.0910` | `1.0240 / 1.0460` | `1.5257 / 20.8173` | `77.93` / `78.24` |
| `dx12_area_proxy` | `8.9197 / 41.9254` (`[17.5009, 0.3385]` / `[42.0229, 41.8279]`) | **`0.2841 / 0.3029`** | `0.0898 / 0.0916` | `1.0159 / 1.0433` | `1.4347 / 35.6105` | `80.45` / `79.53` |
| `dx12_wide8` | `4.4410 / 31.8852` (`[5.6638, 3.2183]` / `[21.9335, 41.8368]`) | `0.3632 / 0.3763` | `0.2951 / 0.8292` | `1.0176 / 1.0474` | `1.7103 / 33.0107` | `78.37` / `79.84` |
| `dx12_area_wide8` | `8.2013 / 34.1994` (`[13.4190, 2.9835]` / `[26.5704, 41.8284]`) | **`0.2857 / 0.3126`** | `0.2950 / 0.2964` | `1.0221 / 1.0435` | `1.6451 / 33.7685` | `79.11` / `79.75` |

**Interpretation (measured vs inferred):**
- **Measured:** Candidate B `dx12_area_proxy` is faster than shipping 4-tap `proxy()` on both uncontended queues (`0.3260` vs `0.4179 ms` compute; `0.2796` vs `0.3617 ms` Direct graphics) and keeps `proxy_gfx_ms` flat at `0.284–0.286 ms` p50 (`0.303–0.313 ms` p95) under 4-shader contention. Hoisted `dx12_wide8` adds `~0.205 ms` to `refine_motion_ms` (`0.090 -> 0.295 ms`).
- **Inferred:** Under 4-shader Direct contention, all 4 arms show multi-millisecond `proxy_compute_ms` queuing tails (`27.2–41.9 ms` p95 mean), indicating WDDM/Adreno `COMPUTE` queue starvation behind the 4-shader Direct bursts rather than shader ALU cost (`gfx` stayed `< 0.39 ms` p95 across every arm). In live gameplay with DX12 Overlap's adaptive `ProxyRouter`, `dx12_wide8` and `dx12_area_proxy` should therefore be evaluated both for flicker/pan quality and router queue selection (`dx12_area_proxy` + `wide8` costs `+0.13 ms` net GPU vs baseline uncontended: `1.690` vs `1.633 ms`).

---

## 5. CLI Flags & Registered Arms

- **Overlay CLI flags ([universal_hexagon_overlay.cpp](../native/universal_hexagon_overlay.cpp)):**
  - `--dx12-area-proxy` / `--no-dx12-area-proxy` -> JSON telemetry `dx12_area_proxy` (defaults `true` on DX12 Overlap when `!resolve_compute`)
  - `--dx12-wide-refine` -> JSON telemetry `dx12_wide_refine` (`false` by default)
- **`scripts/presentation_modes.py` (`RENDERER_TRIALS`):**
  - `dx12-direct-clock-overlap` (now defaults to Candidate B `dx12_area_proxy=true`), `dx12-direct-clock-4tap-overlap` (`--no-dx12-area-proxy` control)
  - `dx12-direct-clock-area-overlap`, `dx12-direct-clock-wide8-overlap`, `dx12-direct-clock-area-wide8-overlap`
- **`scripts/async_schedules.py` (`DX12_TRIALS`):** `dx12-area`, `dx12-4tap`, `dx12-wide8`, `dx12-area-wide8`
- **`scripts/async_duel.py` (`COOP_TRIALS`):** `area`, `4tap`, `wide8`, `area-wide8`

---

## 6. Live Unlocked-Desktop Validation (`display_lab` & Clair Obscur Runs 1–5)

### `display_lab` (Synthetic DX11 120 Hz HDR, `--seconds 15 --rounds 2 --trace --gpu-time`)
Restored [display_probe.cpp](../native/display_probe.cpp) compilation (`#include "vk_correction_pacing.hpp"` moved above `namespace {` and `bool identity_match = false;` added to local `struct Match`), then verified **`16 / 16` runs `status=ok`** ([results/display_lab/1797982401506209100/summary.json](../results/display_lab/1797982401506209100/summary.json), `verification.json` `status=ok`, `chart_fp16=true`):
- **Target (`source.exe`):** Held **present mode `8`** at `119.53–119.93 FPS` with `0` drops and `target.display_delay p95 = 33.19–33.27 ms` (`p50 = 32.72–33.14 ms`) across all 8 arms.
- **`proxy` plane:** Mode `4`, `109.66 / 111.53 FPS`, **`0 / 0` drops**, `gpu_interval p50 = 0.662 / 0.610 ms` (`p95 = 1.153 / 1.285 ms`), `plane.display_delay p95 = 15.33 / 15.36 ms`.

### Live Clair Obscur: Expedition 33 (`2880×1800` HDR Borderless, `2x_320_384`, HAGS `enabled`)

| Session (`r0` \| `r1`) | Arm / Condition | `off` / Matched Window Game FPS *(full-session in notes)* | Overlay FPS (`mode 8`) | Overlay `display_delay` p50 / p95 / p99 (ms) | `admission_wait` p95 (ms) | `source_to_present` / `corr_age` p95 (ms) | Fresh Corr/s (`timeouts`) | GPU p50 `proxy/main` (ms) | SoC W |
|---|---|---:|---:|---|---:|---|---:|---|---:|
| **Run 1** ([1797984038239268400](../results/pace-game/1797984038239268400)) | `off` (Med uncap) | `24.20` \| `27.65` | — | Game `mode 4`: `72.4/91.9/95.3` \| `68.3/79.1/83.3` | — | — | — | — | `42.03` \| `41.36` |
| **Run 1** | `dx12-direct-clock-blit` | `23.54` \| `21.75` *(cov `0.834`/`0.842`; full `19.42`\|`18.55`)* | `23.92` \| `21.74` | `39.71/82.18/106.53` \| `40.07/97.86/127.36` | `47.87` \| `48.48` | — (`sup=390`/`367`) | `0.0` (`0`) \| `0.0` (`0`) | — | `42.03` \| `41.99` |
| **Run 1** | `dx12-direct-clock-overlap` | `19.28` \| `21.01` *(cov `0.946`/`0.875`; full `18.17`\|`18.87`)* | `19.19` \| `20.52` | `47.92/106.26/164.73` \| `45.42/104.85/148.11` | `56.15` \| `48.13` | `147.9`/`150.4` \| `102.9`/`111.0` | `14.79` (`3`) \| `17.77` (`1`) | — | `44.02` \| `44.22` |
| **Run 2** ([1797984402479362600](../results/pace-game/1797984402479362600)) | `overlap` *(Med uncap)* | `18.38` \| `18.08` | `22.12` \| `20.28` | `40.4/98.1/106.8` \| `39.4/101.0/122.9` | `48.19` \| `48.08` | `77.9`/`85.1` \| `88.3`/`107.6` | `20.13` (`0`) \| `18.50` (`0`) | `0.83/1.20` \| `0.77/1.21` | `44.74` \| `43.64` |
| **Run 2** | `area-overlap` *(Cand B)* | `18.60` \| `18.08` | `21.28` \| `21.03` | `45.6/98.7/139.4` \| `47.2/90.6/130.8` | `51.21` \| `47.90` | `97.0`/`104.4` \| `87.3`/`97.9` | `18.39` (`1`) \| `19.15` (`0`) | **`0.74/1.19` \| `0.75/1.17`** | `44.31` \| `43.81` |
| **Run 2** | `wide8-overlap` *(`±8`)* | `18.32` \| `18.32` | `19.66` \| `21.63` | `46.7/106.1/146.3` \| `44.1/89.8/129.5` | `56.14` \| `48.03` | `108.8`/`106.2` \| `57.9`/`65.5` | `17.82` (`1`) \| `20.37` (`0`) | `0.79/1.40` \| `0.95/1.25` | `43.85` \| `43.75` |
| **Run 2** | `area-wide8-overlap` | `18.11` \| `18.32` | `19.99` \| `19.64` | `47.7/104.4/115.0` \| `48.0/98.2/106.7` | `56.12` \| `56.19` | `112.6`/`107.6` \| `102.6`/`145.0` | `17.82` (`1`) \| `15.81` (`3`) | `0.69/1.40` \| `0.48/1.41` | `43.49` \| `43.37` |
| **Run 3** ([1797984961588884200](../results/pace-game/1797984961588884200)) | `off` / `overlap` *(Med uncap repeat)* | `25.77` \| `24.80` (`off`), `23.35` \| `23.37` *(cov `0.824`/`0.821`; full `19.39`\|`19.23`)* | `23.66` \| `22.83` | `39.54/89.27/114.30` \| `45.36/89.74/118.40` | `47.89` \| `47.76` | `85.3`/`83.5` \| `85.4`/`75.1` | `21.58` (`0`) \| `21.14` (`0`) | — | `46.73` \| `45.05` |
| **Run 4** ([1797985155396074000](../results/pace-game/1797985155396074000)) | `off` / `overlap` *(Low uncap)* | `27.29` \| `31.85` (`off`) | `24.91` \| `27.97` | `39.27/81.01/107.44` \| `31.16/73.20/97.94` | `39.84` \| `39.65` | `77.5`/`83.8` \| `53.1`/`66.7` | `23.10` (`0`) \| `25.68` (`0`) | — | `45.86` \| `46.88` |
| **Run 5** ([1797985467001375400](../results/pace-game/1797985467001375400)) | `off` / `overlap` *(Low + Max FPS 30)* | `27.66` \| `28.40` (`off`) | `26.85` \| `25.40` | `36.06/80.44/106.09` \| `39.26/81.69/112.40` | `39.71` \| `39.86` | `69.3`/`74.8` \| `119.0`/`116.1` | `24.79` (`0`) \| `21.46` (`1`) | — | `47.44` \| `46.83` |

**Live Conclusions:**
- **Capture/present vs neural cost (Runs 1 & 3 — matched-window correction):** An earlier version of this note cited whole-session `renderer.fps` (`25.62 -> 18.99`, `-25.9%` in Run 1; `25.46 -> 19.31` in Run 3), which included overlay startup while scoring overlay FPS only over the trimmed `[+1s, -3s]` interior window (leaving overlay FPS higher than logged game FPS). Over the matched `[+1s, -3s]` `display.json` window (`source.submitted.fps`), Run 1 measured `24.20 | 27.65 FPS` (`off`, mean `25.93`, round spread `3.46 FPS`, `cov 0.996 | 0.998`), `23.54 | 21.75 FPS` (`blit`, mean `22.64`, `-12.7%`, `cov 0.834 | 0.842`, `overlay 23.92 | 21.74 FPS`), and `19.28 | 21.01 FPS` (`overlap`, `cov 0.946 | 0.875`); Run 3 measured `25.77 | 24.80 FPS` (`off`, mean `25.29`, `cov 0.997 | 0.996`) vs `23.35 | 23.37 FPS` (`overlap`, mean `23.36`, `-7.6%`, `cov 0.824 | 0.821`). Because Run 1's matched `blit` delta (`-3.28 FPS`) is smaller than the `3.46 FPS` spread between the two `off` rounds (and `0-blit` at `23.54` sits within `0.66 FPS` of `0-off` at `24.20`), a large `blit` game-FPS tax is unproven (and separate `capture-only` / `cover-only` arms are unnecessary), while the `82.2–97.9 ms` overlay p95 display delay and `47.9–48.5 ms` p95 `admission_wait` in `blit` remain unchanged (`+2.0–2.8 W` SoC power for full Overlap at `44.0–44.2 W`).
- **Live `--dx12-area-proxy` (Run 2):** Candidate B ran faster on live game frames (`0.74–0.75 ms` p50 proxy vs `0.77–0.83 ms` 4-tap) at matched FPS and lower mean overlay p95 (`94.7 ms` vs `99.6 ms`), while `--dx12-wide-refine` added the expected `~0.20 ms` main GPU work (`1.40–1.41 ms` vs `1.17–1.21 ms`).
- **FPS-cap headroom gate (Runs 3–5):** UE5 reset custom `FrameRateLimit=24.000000` back to `0.000000` on launch in Run 3, and in Run 5 (`Low`, FSR4 Performance) `off` hovered `27.7–28.4 FPS` below `30` (with no Ultra Performance tier exposed in-game), so neither Run 4 (`Low` uncapped) nor Run 5 isolated a sustained idle-GPU headroom gap (`-22%` to `-30%` vs Run 1, but `-9.0%` to `-18.4%` vs Run 3). Generic FPS-cap user guidance stays **unproven**.
- **Full `22 / 60 / 120 FPS × ages 1..3` offline realignment validation under the `r24` area proxy:** See [docs/R27_REALIGNMENT_AREA_PROXY.md](R27_REALIGNMENT_AREA_PROXY.md) (`step5_ready_shipping` at `60 FPS / age 1` via `rev_60fps_a1` `24.00% -> 64.26%`, while `22 FPS` fast pans `1000–2000 px/s` and `age = 2..3` at `2000 px/s` / `age = 3` reversals remain below `50%`).
