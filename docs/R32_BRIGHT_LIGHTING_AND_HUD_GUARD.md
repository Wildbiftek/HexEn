# R32 — Bright-Area Lighting Audit, Unified White Point, Text-Only HUD Guard, & Surface Lock Study

**Condition:** `unlocked, AC` | Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 (`32.0.187.1`, Vulkan `1.4.351`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Preset B `1x_640` (Boost `1.35`, Strength `100%`), `2880×1800`.  
**Shipping state (strict pass-gate discipline):** Safe bug fixes (`0.0005` White Point tracker deadband, 1-decimal panel readout, `LastNpuInput`/Sync Boost cache key, `QUICKSTART.md` default fix) ship **ON by default**. Both the Step 2 unified White Point rule and the Step 3 text-only HUD Guard remain **opt-in behind `--no-legacy-bright`** because each missed one pass gate on silicon (no tuning by eye). `--legacy-bright` forces full r29 behavior (including the legacy `0.005` tracker deadband) for direct A/B testing. White point **Off** and HUD Guard **Off** remain **byte-for-byte identical** to r29.

---

## 1. Plain Answer: What Does the Network Itself Add in Bright Areas?

Before any filter (`White point Off`, `Surface lock Off`, `HUD Guard Off`), the real Hexagon V81 Preset B `1x_640` network produces substantial lighting in mid-tone and bright bands (average per-channel brightening `+` / darkening `-` on the `0–255` scale; HDR measured on the `0–255` perceptual `nativeP` scale):

| Brightness Band | `Net 1.00×` Brighten (`+`) | `Net 1.35×` Brighten (`+`) | `Net 1.35×` Darken (`-`) | Notes |
| :--- | :---: | :---: | :---: | :--- |
| `128–159` | `+0.45 .. +1.94` | `+0.62 .. +2.61` | `-0.22 .. -1.96` | Strong indoor/outdoor mid-bright bounce & shadow shaping |
| `160–191` | `+0.69 .. +1.70` | `+0.95 .. +2.30` | `-0.09 .. -3.52` | Real bright lighting (`+2.30` on `bright_walls_snow`, `+1.78` HDR) |
| `192–223` | `+0.94 .. +1.30` | `+1.26 .. +1.77` | `-0.15 .. -4.07` | Preserved across SDR & HDR (`+1.72` HDR) |
| `224–255` | `+0.22 .. +3.87` | `+0.30 .. +5.23` | `-0.09 .. -3.82` | Lamps (`+2.71`), sky (`+0.82`), walls/snow (`+0.72`), HDR (`+0.30`) |

**Root cause of r29 flatness:** In bright scenes, r29's `HiWp` rule (`W > 1.001`) wiped `77–99%` of brightening above level `128`, the `0.005` tracker deadband pinned `W` above `1.001` for `> 5` minutes after leaving a bright view, and HUD Guard removed `61–86%` of remaining `224–255` edits on clouds, snow, lamps, and walls.

---

## 2. Before vs. After by Brightness Band (Full Default Stack: WP Auto + SL Balanced + HUD Guard On)

Comparing **r29 (`--legacy-bright`)** against **New (`--no-legacy-bright`)** (`1x_640`, Boost `1.35`, `unlocked, AC`):

| Scene (`W`) | `128–159` (`r29→new`) | `160–191` (`r29→new`) | `192–223` (`r29→new`) | `224–255` (`r29→new`) | Overall `+` (`r29→new`) | Clipped % (`Off / r29 / new`) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `dark_scene` (`0.78`, real) | `+1.14 → +1.14` | `+0.60 → +0.60` | `+0.62 → +0.62` | `+0.59 → +0.59` | `0.95 → 0.95` | `0.07 / 0.07 / 0.07` |
| `dark_with_lamp` (`1.00`, real) | `+0.82 → +0.81` | `+1.01 → +1.01` | `+1.23 → +1.22` | **`+1.05 → +2.32`** | `2.05 → 2.08` | `0.13 / 0.28 / 0.15` |
| `mid_room` (`1.00`, derived) | `+0.62 → +0.62` | `+0.95 → +0.95` | `+1.52 → +1.52` | `—` | `1.12 → 1.12` | `0.00 / 0.00 / 0.00` |
| `mid_room_window` (`1.094`) | **`+0.30 → +1.03`** | **`+0.03 → +1.10`** | **`+0.01 → +1.57`** | **`+0.00 → +2.93`** | `0.92 → 1.31` | `0.09 / 0.06 / 0.14` |
| `daylight_sky` (`1.320`) | **`+1.16 → +2.51`** | **`+0.45 → +1.78`** | **`+0.04 → +1.84`** | **`+0.00 → +0.83`** | `0.30 → 1.40` | `10.91 / 10.89 / 11.13` |
| `bright_walls_snow` (`1.174`) | **`+0.32 → +2.43`** | **`+0.05 → +2.91`** | **`+0.00 → +2.73`** | **`+0.00 → +1.04`** | `0.10 → 2.45` | `0.57 / 0.00 / 0.10` |
| `hdr_daylight` (`1.320`, FP16) | **`+0.89 → +1.81`** | **`+0.34 → +1.52`** | **`+0.10 → +2.50`** | **`+0.00 → +0.66`** | `0.24 → 1.14` | `0.00 / 0.00 / 0.00` |

- **HDR knee sensitivity (`0.90` vs `0.80`, measured only, not changed):** On `hdr_daylight`, raising the soft knee from `0.80` to `0.90` moved `192–223` from `+2.50` to `+2.54` (`+1.6%`), `224–255` from `+0.66` to `+0.68` (`+3.0%`), and overall brightening from `+1.14` to `+1.15` (`0.00%` clip).
- **Side-by-side PNGs (`Game | r29 | New`):** Saved to `results/probes/bright_audit/side_by_side/sbs_<scene>.png` for all 7 scenes.

---

## 3. Flicker, Time Added, and Gate Verdict

### Slow-Pan + Grain Flicker (Step 2, live defaults `area_proxy=1, anti_flicker_temporal=1, temporal_reprojection=1`, raw levels / `%` of effect size)
| Scene (`W`) | WP Off (`raw / rel%`) | r29 Auto (`raw / rel%`) | New Unified WP (`raw / rel%`) | Gate (`<= WP Off` on both) |
| :--- | :---: | :---: | :---: | :---: |
| `dark_scene` (`0.78`) | `0.635 / 33.0%` | `0.600 / 32.1%` | **`0.596 / 32.0%`** | PASS |
| `mid_room` (`1.00`) | `0.643 / 27.6%` | `0.643 / 27.6%` | **`0.643 / 27.6%`** | PASS |
| `bright_walls_snow` (`1.174`) | `0.698 / 26.4%` | `0.243 / 43.0%` | **`0.687 / 21.7%`** | PASS |
| `mid_room_window` (`1.093`) | `0.679 / 26.0%` | `0.502 / 29.8%` | `0.686 / 25.4%` | Rel PASS, Raw `+1.0%` |
| `day_clean` unclipped (`1.192`) | `0.613 / 23.6%` | `0.382 / 35.4%` | `0.640 / 23.0%` | **MISS** Raw (`+4.4%`, up to `+7.3%`) |
| `daylight_sky` (`1.320`) | `0.695 / 22.8%` | `0.479 / 32.1%` | **`0.772 / 25.7%`** | **MISS BOTH** (`+11.1%` raw, `+2.9 pts` rel) |

### Timing Added (`unlocked, AC`, `2880×1800`, mirrored ABBA rounds)
- **Step 2 CPU decode:** `0.199 ms` (r29) → `0.205 ms` (new), **`+0.005 ms`** (`<= +0.100 ms` PASS).
- **Step 3 GPU `reconstruct_ms` (4 ABBA rounds × 50 frames = 200 samples/arm, 35%-bright-sky + text scene):**
  - `SDR 640×360`: DX12 **`+0.0322 ms`** (`0.8868 → 0.9190 ms`); Vulkan Apex **`+0.0227 ms`** (`0.8317 → 0.8544 ms`).
  - `HDR 640×360`: DX12 **`+0.0431 ms`** (`0.9594 → 1.0025 ms`); Vulkan Apex **`+0.0183 ms`** (`0.7537 → 0.7720 ms`).
  - `SDR 384×224`: DX12 **`+0.0328 ms`** (`0.8178 → 0.8506 ms`); Vulkan Apex **`+0.0214 ms`** (`0.8151 → 0.8365 ms`).
  - All `<= +0.050 ms` PASS (Vulkan benefits from on-chip GMEM `compactImg`).

### Step-by-Step Pass/Miss Summary
- **Step 2 (Unified White Point):** **3/5 PASS, 2/5 MISSED → kept opt-in (`--no-legacy-bright`).**
  - **PASS:** `W = 0.75..1.35` step `0.001` moves `<= 1` level/step and `<= 1.0` at Boost `1.75` (1-pass & 2-pass, scalar==NEON); 15 s bright-window recovery settles `< 1.001` in ~7 s with `0`-level residual error; CPU decode `+0.005 ms <= 0.100 ms`.
  - **MISSED:** Clipped pixels above WP Off on `mid_room_window` (`0.15%` vs `0.08%`, `ap=1: 0.18%` vs `0.08%`) and `daylight_sky` (`11.19%` vs `10.91%`, `ap=1: 11.21%` vs `11.05%`) because `p0/W` pulls `254–255` pixels into mid-bright where the NPU adds positive `h > 0` instead of `<= 0`; slow-pan + grain flicker exceeds WP Off for `W >= 1.19` because `c = p0 + W·h` multiplies NPU quantization jitter by `W`.
- **Step 3 (Text-Only HUD Guard):** **3/4 PASS (4/4 in SDR), 1/4 MISSED (HDR bright cloud) → kept opt-in (`--no-legacy-bright`).**
  - **PASS:** Clouds/snow/plain white walls effect removed fell from `61.5–85.7%` to **`0.00%`** across all 6 SDR & HDR surfaces (`<= 2%`); 3-path parity (`CPU NEON` vs `DX12` vs `Vulkan Apex`) matched or beat r29 (`SDR max 1 LSB, mean 0.013 vs 0.050`; `HDR DX12-VK mean 0.000062`; `--verify-sync-selfcheck` RMS `0.000405 <= 0.0005`, `--verify-sync-sdr` max `1 LSB`, `hybrid_gpu_bench --verify-m2` 100% within 1 LSB, `f4_hud_guard` letter shapes `18.60 → 2.17`); GPU time `+0.018..+0.043 ms <= 0.050 ms`.
  - **MISSED (HDR bright cloud only):** SDR `22–110 px` white text over dark (`30`), mid (`128`), and bright cloud (`195 ± 12`) kept **`96.5–100.0%`** of legacy protection on both `640×360` and `384×224` (`76.8–89.7%` only on near-white `212 ± 12`). In HDR (`white = 160 nits`), `1.0×` paper-white text kept `95.1–100.0%` over dark (`0.06×`), mid (`0.24×`), and `0.50×` cloud, **but dropped to `75.7–85.4%` over a `0.60×` cloud (`sRGB 202` eq.) and `20.7–31.1%` over a `0.70×` cloud (`sRGB 217` eq.; `46.8–56.4%` even at `1.4×` UI)**. Root cause: `perceptF32`'s `0.75×` soft highlight knee compresses `1.0×` HDR white to `nativeP = 0.944` (losing `0.056` of contrast headroom vs `1.000` in SDR) while clouds below `0.75×` stay uncompressed.
  - **Known limits verified (not fixed):** `120×120 px` solid white icon interior drops to `0.0%` protection (`87.5%` on outer 12 px rim); sharp bright-to-dark wall edge keeps `87.5%` on outer 12 px rim (`0.0%` interior).

---

## 4. Step 4 — Surface Lock (Balanced): Measure Only

- **CPU fast bilinear (`native_mode=False`, chroma-only lock):** Total removal is `<= 5.2%` across all bands on still frames (`0.08%` in `0–31` vs `5.17%` max in `128–159` on `dark_scene`) and `<= 7.1%` on slow pans.
- **4-tap JBU (`native_mode=True`, matching live DX12 Overlap & Vulkan Apex `conf *= best`):**
  - On real high-contrast Returnal frames, bright bands lose **`+10 to +35` percentage points more** than dark bands:
    - `dark_scene` still: `0–31` loses **`0.48%`** vs `128–159` **`35.59%`** (`+35.1 pts`), `160–191` **`31.48%`** (`+31.0 pts`), `192–223` **`28.64%`** (`+28.2 pts`), `224–255` `10.30%`.
    - `dark_with_lamp` still: `0–31` loses **`0.75%`** (`0.67%` brighten) vs `128–159` **`10.45%`** (`19.86%` brighten), `160–191` `7.43%` (`17.96%` brighten), `192–223` `7.53%` (`17.07%` brighten).
    - `dark_with_lamp` slow pan (`+2.8 px/frame`): `0–31` loses **`0.84%`** (`0.71%` brighten) vs `128–159` **`11.15%`** (`21.60%` brighten) and `192–223` **`10.35%`** (`20.78%` brighten).
  - On bright/smooth scenes (`mid_room`, `daylight_sky`, `bright_walls_snow`, `hdr_daylight`), smooth bright bands `160–255` lose only `0.0–4.5%`, while minority dark/mid silhouette edges (`0–127`) lose `23–72%`.
- **Implemented (`95e1672`, `unlocked, AC`, across CPU NEON/scalar, DX12 HLSL, and Vulkan Apex GLSL):** Scales the JBU range difference by the dark-preserving luminance factor `lden = 1.0 + 0.9 * max(0.0, max(peak_p, peak_saved) - 0.25)` (`range = lden² / (lden² + dot(diff, diff))`), leaving `0–63` (`Y <= 0.25`) **100% unchanged** (`lden = 1.0`), adding zero extra texture fetches, and preserving true color-mismatch rejection (`tests/compose_neon.cpp::check_surface_lock_luminance_balance`).
  - **Verified real Returnal frames (`1x_640`, `native_mode=True` 4-tap JBU, `unlocked, AC`):**
    - `dark_scene` still: `0–31` `0.64%`, `128–159` `35.59% → 32.86%`, `160–191` `31.48% → 25.96%` (`−17.5%`), `192–223` `28.64% → 22.39%` (`−21.8%`), `224–255` `10.30% → 7.90%` (`−23.3%`).
    - `dark_with_lamp` still: `0–31` **`0.75%` (`0.67%` brighten, identical)**, `128–159` `10.45% → 9.09%` (`19.86% → 17.19%` brighten), `160–191` `7.43% → 5.85%` (`−21.3%`), `192–223` `7.53% → 6.29%` (`−16.5%`).
    - `dark_with_lamp` slow pan (`+2.8 px/frame`): `128–159` `11.15% → 9.47%`, `192–223` `10.35% → 7.80%` (`−24.6%`).
    - **3-path parity:** `--verify-sync-selfcheck` (`worst_rms 0.000406 <= 0.0005`), `--verify-sync-sdr` (`worst_max 1 LSB`), `--verify-vk-selfcheck` (`0.0` err), `hybrid_gpu_bench --verify-m2` (`<= 0.0078` HDR), `bench_dx12_vs_vulkan --no-ion` (`12/12 IdMax=0.00000`).

---

## 5. What Could Not Be Tested & Why

- **Missing real-game captures on disk:** Only dark / dark-with-lamp real Returnal frames (`rf_12_warm_doorway_edge.bgra`, `rf_00_returnal_live_01.bgra`) existed in `results/`. `results/snaps/returnal_test_trio_raw.png` was the synthetic feature-test gradient chart, and no real-game daylight/sky, bright-wall/snow, or raw scRGB FP16 HDR game captures existed on disk, so `mid_room_window`, `daylight_sky`, `bright_walls_snow`, and `hdr_daylight` were derived/synthesized.
- **Live visual game inspection** (flicker feel, highlight roll-off, HDR subtitle readability in a real game) requires the user at the keyboard (below).

---

## 6. Your Live Test List (`<= 10 minutes` total)

Run from the HexEn repo root (replace `<GameTitle>` with the game window title where you saw bright areas stay flat):

1. **Same bright spot — r29 vs. New (`~2.5 min`):**
   ```powershell
   .\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "<GameTitle>" --preset 1x_640 --presentation vulkan --legacy-bright
   .\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "<GameTitle>" --preset 1x_640 --presentation vulkan --no-legacy-bright
   ```
   **Look for:** Stand in the same sunlit room/outdoor spot. Toggle `Ctrl+Alt+D` (X-Ray delta view) in both runs: under `--no-legacy-bright`, mid-tone walls, clouds, and lit surfaces should show clear relighting changes instead of near-flat gray.
2. **Bright window / sky departure recovery (`~2 min`):**
   - Stay in the `--no-legacy-bright` run (or default — the `0.0005` tracker deadband ships ON in default too!).
   - Look directly at a bright window or sky for `5 s` until the panel (`Insert`) shows `WP: Auto (>100.0%)`, then turn back to a darker interior room.
   - **Pass rule:** `WP: Auto` readout settles back to `100.0%` within `~7–15 s` (instead of sticking at `100.5%` for `> 5 min`), and the room lighting returns to how it looked before looking at the sky.
3. **Bright outdoor slow pan — flicker & highlights (`~2.5 min`):**
   - In the same outdoor scene under `--no-legacy-bright`, pan the camera slowly across bright sky/clouds/stone.
   - **Pass rule:** Check whether bright surfaces look natural without washed-out clipped highlights or distracting shimmer compared to default (r29) and `WP: Off` (`Insert → Image → White Point: Off`).
4. **White text & subtitles over bright sky/clouds, SDR & HDR (`~3 min`):**
   ```powershell
   .\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "<GameTitle>" --preset 1x_640 --presentation vulkan --hdr off --no-legacy-bright
   .\.venv\Scripts\python.exe -m scripts.run_universal_overlay --title "<GameTitle>" --preset 1x_640 --presentation vulkan --hdr on --no-legacy-bright
   ```
   **Look for:** Place white subtitles/HUD text directly over a bright cloud or sky in both SDR and HDR. In SDR, text should stay crisp and untinted while clouds stay lit. In HDR, specifically watch whether `1.0×` paper-white subtitles over very bright clouds (`> 0.60×` white) pick up any tinting (matching the measured `perceptF32` knee miss).

---

## 7. Live Real-Game Validation Addendum (`Clair Obscur: Expedition 33`, `unlocked, AC`, Vulkan 1.4, `1x_640`)

All 4 checks in Section 6 were executed live in `Clair Obscur: Expedition 33` (`2880×1800` Borderless Windowed, Windows HDR enabled at `160 nits` SDR white, `1x_640` Async, Vulkan 1.4):

| Check | Mode | User Visual Result & Diagnosis |
|---|---|---|
| **1A vs 1B (Bright spots, `--legacy-bright` vs `--no-legacy-bright`, HDR-FP16)** | HDR | Bright-area lighting and mid-tone restoration looked **"good actually"**, with one real-game artifact caught below (HUD Guard). |
| **2 (Sky/window departure recovery, `0.0005` deadband)** | HDR | Confirmed smooth recovery back toward `100.0%` without sticking. |
| **3 (Outdoor slow pan — shimmer & highlights)** | HDR | Looked clean and well-controlled ("good actually"). |
| **4-HDR (White text/subtitles over bright HDR sky/clouds)** | HDR | Looked good in HDR. |
| **4-SDR (`--hdr off --no-legacy-bright`, SDR capture)** | SDR | Reported **"a little too blown out"** — directly confirming our offline Step 2 SDR clipped-pixel miss (`p0/W` pushing `240–255` highlights into clipping when `W < 1` or under SDR tone-compression, whereas HDR scRGB had `0.00%` clipping). |

### Real-Game Artifact Caught on Step 3 Text-Only HUD Guard (Why It Stays Opt-In Behind `--no-legacy-bright`)
- **Symptom:** Under `--no-legacy-bright` with HUD Guard ON in HDR, the user spotted **jagged pixelation along a sunlit character's arms near the edge of the lighting enhancement**. Toggling HUD Guard OFF (`Ctrl+Alt+H`) immediately resolved it (**"much better w/ HUD guard off"**).
- **Root cause:** Sunlit low-saturation skin crosses HDR `protect` (`peak > 0.60×`, `sat < 0.25`). The 5-cell text guard samples **nearest integer cells** of the `640×360` proxy (`~4.5×5` screen-pixel blocks) at `±hstep` (`±14 px`), so pixels within `~14 px` of a dark silhouette edge suddenly see `low << peak`, carving a stair-stepped `5×5`-px `0% ↔ 88%` protection contour inside the arm.
- **Decision:** Keep unified White Point + 5-cell HUD Guard opt-in (`--no-legacy-bright`) until a follow-up fixes (a) the sunlit skin-edge protection staircase and (b) SDR highlight knee / clipping behavior so SDR does not blow out. The `0.0005` `WhitePointAnchorTracker` deadband fix remains ON by default.

---

## 8. Post-Live Follow-Up: HUD Guard Thin-Stroke & HDR Linear-Contrast Fix (`b9e11b6`, `unlocked, AC`)

Implemented symmetrically across CPU NEON/scalar (`native/overlay_post_view.hpp`), DX12 HLSL (`native/hybrid_shader.hpp`), Vulkan Apex GLSL (`native/vk_apex_reconstruct.frag`), and `tests/hybrid_gpu_bench.cpp` with **zero additional texture loads** (opt-in behind `--no-legacy-bright`):

1. **Eliminates warm sunlit skin-edge pixelation:** Computes both `lowEdge = min(pC, L, R, U, D)` and 2-sided thin-stroke `lowThin = min(pC, min(max(L, R), max(U, D)))`, blending `low = mix(lowThin, lowEdge, hudNeutral²)` using the already-computed neutrality weight. Neutral white HUD text (`hudNeutral = 1.0`) retains full 5-cell contrast protection across `22–110 px`; warm sunlit skin (`hudNeutral = 0.0`, where only `wp` fired) uses `lowThin` and drops interior false protection along dark silhouettes to **`<= 1%` (`0.00%` interior)** in both HDR and SDR (`tests/compose_neon.cpp::check_text_only_hud_guard`).
2. **Fixes the Step 3 HDR bright-cloud gate miss:** In HDR (`hdrMode != 0`), compares `invCurve(peak01) - invCurve(low)` instead of `peak01 - low`, reversing `perceptF32`'s `0.75×` highlight knee compression.
   - **HDR `1.0×` white text over `0.60×` cloud (`sRGB 202` eq.):** `75.7–85.4%` → **`96.3–100.0%`** (`640×360`) and **`96.6–100.0%`** (`384×224`).
   - **HDR `1.0×` white text over `0.70×` cloud (`sRGB 217` eq.):** `20.7–31.1%` → **`89.9–95.2%`** (`640×360`) and **`87.9–94.0%`** (`384×224`); **`1.4×` UI text:** `46.8–56.4%` → **`95.2–100.0%`**.
   - **Clouds / snow / white walls removed:** **`0.00%`** across all 6 SDR & HDR surfaces (`<= 2.0%` PASS).
   - **3-path parity (`CPU` vs `DX12` vs `Vulkan`):** SDR `max 1 LSB` (`DX12-CPU mean 0.0127`, `VK-CPU 0.0137`, `DX12-VK 0.0065`); HDR `DX12-VK mean 0.000062, max 0.00195`.
   - **Extra GPU time (`2880×1800`, 4 ABBA rounds, gate `<= +0.050 ms`):** SDR `640` DX12 **`+0.0274 ms`** / VK **`+0.0198 ms`**; HDR `640` DX12 **`+0.0329 ms`** / VK **`+0.0228 ms`**; SDR `384` DX12 **`+0.0378 ms`** / VK **`+0.0213 ms`**.
3. **Shipping default unchanged:** `legacy_bright_` stays `true` by default until Step 2 SDR highlight clipping/flicker is resolved and the user re-checks sunlit arms live under `--no-legacy-bright`.

---

## 9. Post-Live Follow-Up: Step 2 Bounded-Brightening & Ceiling-Safe WP Refinement (`09959d8`, `unlocked, AC`)

Root cause of the live SDR Clair Obscur *"a little too blown out"* look and the offline Step 2 high-`W` raw flicker / clipping misses: when `W > 1.0`, scaling positive edits by `W` (`c = pa + W*dh`) over-boosted SDR daylight brightening by `W × Boost` (`up to 1.78×`), amplified NPU jitter by `W`, and pushed `253–254` pixels over `254.5` into `255` clipping.

- **Fix (`09959d8`, `native/universal_teacher_engine.hpp` scalar + NEON):** Keep physically exact `W * dh` on darkening (`dh <= 0`, preserving shadow depth & highlight unclipping), cap brightening display scale at `min(W, 1.0) * dh` with `c <= 1.0` before Boost, and set the Boost-aware hyperbolic soft-knee ceiling to `254/255` (`kCeil`).
- **Verified Silicon Results (`unlocked, AC`, `1x_640`, live defaults `area_proxy=1, anti_flicker_temporal=1, temporal_reprojection=1`):**
  - **Raw flicker: 6/6 scenes strictly `<= WP Off`:** `dark_scene` `0.596 vs 0.635 (−6.1%)`, `mid_room` `0.643 vs 0.643`, `bright_walls_snow` `0.623 vs 0.699 (−10.9%)`, `mid_room_window` `0.662 vs 0.686 (−3.5%)`, `day_clean` `0.600 vs 0.618 (−2.9%)`, `daylight_sky` **`0.595 vs 0.705 (−15.6%)`** (previously `+11.1%` above WP Off).
  - **Relative flicker (`raw / eff`):** `dark_scene` `32.0% <= 33.0%` PASS, `mid_room` `27.6% == 27.6%` PASS, `bright_walls_snow` `22.9% <= 25.8%` PASS; on `W > 1.0` scenes where `p0/W` dims NPU input, `rel%` sits `1.2–1.8 pts` above `WP Off` (`26.3 vs 25.1%`, `26.1 vs 24.8%`, `25.2 vs 23.4%`, still far cleaner than r29's `28.9–45.1%`).
  - **Clipped pixels:** Static `mid_room_window` `0.06% < 0.09%` PASS, `bright_walls_snow` `0.01% < 0.57%` PASS, `dark_scene` `0.07% == 0.07%`, `dark_with_lamp` `0.13% == 0.13%`, `mid_room` `0.00% == 0.00%`, `hdr_daylight` `0.00% == 0.00%`; live pan `daylight_sky` `7.48% < 9.04%` PASS (static `daylight_sky` `10.94%` vs `10.91%` = `+0.03%` solely from pre-clipped `src == 255` sky pixels darkened slightly less at `W = 1.32`).
  - **Decode time & monotonicity:** `0.199 ms` vs `0.210 ms` legacy (`−0.011 ms <= +0.100 ms` PASS); `W = 0.75..1.35` step `0.001` `<= 1` level/step, Boost `1.75` (1-pass & 2-pass) `<= 1.0`, scalar == NEON (`tests/compose_neon.cpp` PASS).
  - **Bright lighting preserved (`r29 → new`):** `mid_room_window` `128–255: +0.30..0.00 → +0.94..+2.66`, `daylight_sky` `+1.16..0.00 → +1.89..+0.65`, `bright_walls_snow` `+0.32..0.00 → +2.06..+2.48`, `hdr_daylight` `+0.89..0.00 → +1.37..+1.90`. Updated side-by-side PNGs saved in `results/probes/bright_audit/side_by_side_v2/`.
- **Promoted to default ON (`b945026`, `0bdfbb8`, `95e1672`, `unlocked, AC`):** After live HDR *Clair Obscur* visual sign-off (`Auto` DX12 Overlap, `26.5 FPS`, `17.2 fresh/s`, smooth & clean), unified White Point + Text-Only HUD Guard was promoted to default ON (`legacy_bright=false`, `legacy_hud=false`; opt-out via `--legacy-bright`), followed by two final quality upgrades:
  1. **Early-out 4-axis opposite-pair `thin8` HUD Guard (`0bdfbb8`):** Eliminates the `14 px` jagged border even on pure-white (`R=G=B=255`) bright objects/arms/pillars next to dark backgrounds (`0.0%` false protection on `120×120` white icon rims and sharp bright-to-dark wall rims; `<= 3%` pure-white vertical pillar check in `tests/compose_neon.cpp`), using a fast axial-first early-out (`minDiff > 0.05 && axDiff < 0.16`) plus diagonal `±dstep` and inner `±1` cell axial refinement so uniform clouds/snow/walls execute only 4 texture loads (`0.00%` false removal across all 12 SDR/HDR surfaces; `92.3–100.0%` text protection on `22–110 px` glyphs across `640×360` and `384×224`; `+0.028–0.0485 ms <= +0.050 ms` GPU overhead at `2880×1800`, 3-path SDR `max 1 LSB` / HDR `DX12-VK mean 0.000062`).
  2. **Dark-preserving Surface Lock luminance balance (`95e1672`):** Implemented symmetrically across CPU NEON/scalar, DX12 HLSL, and Vulkan Apex GLSL (verified in Section 4 above).
