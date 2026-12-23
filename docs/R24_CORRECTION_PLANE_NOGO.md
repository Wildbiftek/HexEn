# r24 · Correction-Only Transparent Overlay: Closeout & No-Go Record

**Decision: NO-GO.** The correction-only transparent overlay path is closed. Do **not** run live Steps 2–3 (Windows blending / DWM FP16 readback) and do **not** build a lagged velocity estimator for this design.

**Hardware & Scope:** Real Hexagon V81 Preset B (`2x_320_384`), `42` unique NPU inferences at native `2880×1800` linear FP16 scRGB HDR (`white = 2.0`, `160` nits), `90` plane configurations in [scripts/correction_plane_study.py](../scripts/correction_plane_study.py), saved in `results/correction_plane/1797973075078166300/` (`report.html`, `summary.json`, 9 PNG strips). Auto defaults, shipping C++ players, and `display_lab` were left untouched.

---

## Summary of Step 1 Findings

| Item | Result | Disposition |
|---|---|---|
| **Steady motion (`hold`)** | **`0 / 70` configs pass.** Best `17 ms` `40 px` moving-edge benefit across `250 / 1000 / 2000 px/s` was `30.2%` un-faded (`32.8%` with `lag_only` fade), far short of the `>= 50%` gate, leaving a visible `17 px` ghost stripe at `1000 px/s`. At `86 ms`, un-faded `hold` was roughly as bad as no correction (`1.00–1.06×`). | **Failed / Rejected** |
| **Steady motion (`warp_pred`)** | `13 / 20` passed the `17 ms` (`60.9%–63.6%`) and `86 ms` (`0.58–0.99×`) numeric gates only because they shifted the plane by **exact oracle pan velocity**. | **Relabeled `oracle only (not accepted)`** |
| **Zero-lag `<16 px` detail (`384×224`)** | Even at `0 ms` lag without blur, a `384×224` plane lacks live RGB-JBU guidance and **loses `-12.4%`** on `<16 px` contact shadows/speculars (`-66.6%` at `17 ms` even under oracle `warp_pred`). | **Failed (`384×224` loses micro-detail)** |
| **Cuts, menus, reversals & cadence flicker** | Hard cuts left a `3.3×` no-corr silhouette (`p99 = 0.108–0.110`) for `1–5` frames; sudden reversals pushed oracle `warp_pred` down to `48.5%` (`17 ms`) and `6.4%` (`86 ms`); Clair Obscur irregular cadence raised flicker `1.23–1.43×` vs no correction. | **Unacceptable transition risk** |
| **Encodings (`A`, `B`, `D`, `L`)** | **Encoding `B` (`min_c` gain + positive add) is ruled out:** `0.90–0.94` cut/menu peak flash, `3.23` moving-HDR error, and neon-green WCG blowups. **Encoding `A`** (`-0.400` dark crush) and **Encoding `D`** (`-1.829` bright-HDR crush) both remain **untested through DWM** (`signed_clamped` breaks `A` static identity completely at `0.400` max error). `L` (luma-only) fails `17 ms` edge retention (`43.7%`). | **`B` ruled out; `A`/`D` not tested in DWM** |

---

## Replacement Direction (Tested Next)
1. **Offline realignment gate (`scripts/realignment_study.py`):** Test whether today's **shipping** opaque realignment (`align_display` + `refineMotion` + `RegionGuard` + `LocalMotion`) and `±8`/`±12` wide `refineMotion` controls pass at **Age 1** (`60 FPS`) before pursuing any in-game D3D12 hook (since even an async in-game hook displays a `>= 1`-frame-old edit).
2. **Offline area-averaged `proxy()` (`scripts/proxy_area_study.py`):** Test whether replacing the 4-tap point-sampled `proxy()` with a true area average reduces sub-pixel post-alignment edit flicker on Hexagon V81.
3. **One live Clair Obscur session (requires unlocked desktop):** Test uncapped vs game-capped (`-10%` FPS) vs lighter settings at original FPS to measure whether game-side headroom cuts external Overlap display-delay p95 by `>= 20%`.
