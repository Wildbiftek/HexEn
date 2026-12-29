# HexEn r36 · Active Aero

[Download r36 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261229-r36) · [Keep r35 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261228-r35)

```text
  // HEXEN R36 · ACTIVE AERO             [208 LIVE AC ARMS | 2 ENGINES | 0 FAULTS]
  ────────────────────────────────────────────────────────────────────────────────
   FLOW SHEDDING    [KCD2 ] ████████████  +9.02 GAME FPS | -83.4 ms cAge95 | 7/7 PASS
   GPU DRAW P90     [X2-90] ████████████  38.51 -> 1.89ms| 20.4x FASTER   | -23ms GAP
   CLIFF BUSTED     [UE5  ] ████████████  74.98 -> 50.75 | 0.005 ms PACE  | 7/7 PASS
   ZERO-SORT STATS  [O(1) ] ████████████  0.000011 ms    | ~9,800x FASTER | NO LOCK
   DX12 AREA FOVEA  [SHDR ] ████████████  -92.2% SHIMMER | -44% GPU COST  | DEFAULT
  ────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (default) | Vulkan: shed-flow + pace-before auto + dx12 auto
```

**Shed drag the instant Adreno hits traffic. Strip every sort off the frame loop. Let Vulkan breathe at 43 FPS in CryEngine and crush the 75 ms frame-gap cliff in UE5.**

In **r36 · Active Aero**, we ran **208 live AC arms** (`0` Vulkan faults, `0` DX12 timeouts) with PresentMon display confirmation across **CryEngine** (*Kingdom Come: Deliverance II*) and **Unreal Engine 5** (*Clair Obscur: Expedition 33*), hunted down *KCD II*'s missing `+9 FPS` on Vulkan with hardware GPU timestamps instead of guesswork, took every statistics sort off the hot path, and shipped three AC-proven defaults (all reversible with `--no-*` flags):

1. **Contention Flow-Step Shedding (`08ff211`, `d3ebd9f`) — Default ON (`--vk-contend-shed-flow`):**
   - **What GPU timestamps caught:** We first disproved the suspect Tier 2 FPS gate (*KCD II* Step 0 correlation was inverted at `r = -0.71`, and forcing Tier 2 `nogate` *lost* `−2.59` FPS). One-change-at-a-time isolation (`r36_step4_isolate_640`) exposed the real culprit: Vulkan's GPU flow-step compute + `flowCatchup` (`vk_apex_flow.comp`) on saturated Adreno Node-0 was stalling `17.15%` of draws past `10 ms` (**`gpu_draw` p90 `38.51 ms`, p95 `40.96 ms`**) and doubling CPU compose (`3.92 → 1.83 ms`).
   - **The Active Aero fix:** Automatically suspend GPU flow-step compute + `flowCatchup` while Tier ≥ 1 GPU contention is active (zero pipeline rebuilds; lightweight Oryon motion warp stays on; resumes cleanly as load drops; `--no-vk-contend-shed-flow` opt-out).
   - **Live *KCD II* Async `1x_640` (6×30 s):** `gpu_draw` p90 plunged **20.4×** (`38.51 → 1.89 ms`) and p95 **20.6×** (`40.96 → 1.99 ms`). Game FPS jumped **`+9.02 [+8.06, +9.99]`** (`33.92 → 42.86 FPS`), confirmed `dispFPS` surged **`+8.49`** (`34.30 → 42.58`, statistically tied with DX12 Overlap's `42.26` at `+0.33 [−0.31, +0.97]`), `fresh/s` rose **`+7.44`** (`24.68 → 32.04/s`), `age95` dropped **`−60.9 ms`**, confirmed `cAge95` fell **`−83.4 ms`**, `gap95` tightened **`−23.2 ms`** (`63.1 → 42.5 ms`), and `J/disp` dropped **`−0.285`** (`1.446 → 1.160`, beating DX12's `1.192` at `−0.028 [−0.046, −0.009]`) — **7/7 ALL IMPROVED**.
   - **Live *Clair Obscur* Async `1x_640` (`r36_clair_cliff` & frozen `9ecbc76` `7a`):** Simultaneously eliminated r35's `75 ms` `gap_p95` / `36.5 ms` `pace_wait_p95` cliff! Against r35 `auto`, `gap95` plunged **`−21.3 ms`** (`74.98 → 50.75 ms`), `pace_wait_p95` dropped **`36.47 → 0.005 ms`**, `age95` fell **`−29.8 ms`** (`58.5 ms`), and `cAge95` dropped **`−36.6 ms`** (**7/7 ALL IMPROVED**). On the frozen final build (`9ecbc76`), `7a` `vk_auto` vs `vk_off` passed **7/7 PRIMARY** (`+4.74 fresh/s`, `−64.1 ms` `age95`, `−64.7 ms` `cAge95`, `pickup 2.21 ms`, `gap95 +0.70 ms` `NO MEANINGFUL LOSS`) and `7c` Sync `1x_384` passed **7/7 ALL IMPROVED**.
2. **Zero-Sort O(1) Telemetry Hot Path & Honest Gate Cadence (`1cecbdb`, `2411594`):**
   - Removed all per-frame copy-and-sort passes from `Dx12ComputeInputProducer::stats()` and `present_pacing_stats()` (which previously sorted up to 4,096 samples 4–8× per frame under lock). Replaced them with O(1) lock-light counters (`fast_stats()`: **`0.000011 ms/call`**, **5,871–9,838× faster**; pacing counters **`0.000005 ms/call`** on X2) and RAII pre-reset percentile snapshots (`VkStatsScopeGuard`) so no session or fault path loses data.
   - Fixed Vulkan's Tier 2 FPS gate (`honest_source_fps(dt_total_ms, dropped_frames)`) to always read true source capture timestamps adjusted for dropped frames and log `vk_gate_fps_p50` alongside PresentMon game FPS.
3. **Adaptive O(1) `--vk-pace-before-capture auto` (`3b6b5d6`, `8fe3d7f`, `9ecbc76`) — Default ON:**
   - Pure O(1) `uint8_t` ring (`window=240`, `min_enter=120`, `15% on / 8% off` `wait > 5 ms`, `12%` backed-off enter, `2 s / 5 s` dwell) with seamless runtime toggling (verified `16/16` exact waits, `0` skips, `0` double-waits on Adreno X2-90).
   - Engages automatically in *KCD II* (**6/6 blocks**, `79–89%` active, helping drive `+9.02 FPS` / `−23.2 ms gap95`) while staying **`auto(off)` (`0.0%`, `0` false triggers)** across **100% of *Clair Obscur* blocks** including 20 minutes of sustained `7b` runs (`--no-vk-pace-before-capture` / `--vk-pace-before-capture off` opt-out).
4. **DX12 Continuous Box-Area Foveation (`cf5b4cf`, `6a43b62`, `e27fa35`) — Default ON (`--dx12-foveate-area`):**
   - Ported Vulkan's per-cell foveated area box filter to DX12 Overlap (`--no-dx12-foveate-area` opt-out), cutting edge sub-pixel shimmer by **`−92.2%`** (`max_diff <= 0.000815` vs FP32 reference, zero center degradation).
   - Halved shader cost on Adreno X2-90 (`e27fa35`, single 1..4-rect loop + `areaMidTex` interior threshold `>= 1` tile): `2x_512_640` GPU overhead fell **`−44%`** (`+1.24 → +0.70 ms`), `1x_512→384` fell **`−55%`** (`+1.41 → +0.63 ms`), bringing *Clair Obscur* `2x_512_640` `game_fps` (`−0.24`), `dispFPS`, `fresh_s`, and `J/disp` cleanly inside `NO MEANINGFUL LOSS`.

---

## Live AC Scoreboard (Snapdragon X2 Elite Extreme, `2880×1800` HDR 120 Hz, AC, PresentMon)

Full per-arm tables, paired 95% CIs, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R36_VALIDATION_AND_FINDINGS.md](R36_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r36_clair_summary.json](benchmarks/r36_clair_summary.json), [r36_kcd2_summary.json](benchmarks/r36_kcd2_summary.json)).

| Game & Suite | Mode / Preset | Arm | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 (ms) | Long gap `>1.5×` | pickup p50 (ms) | J/disp | DX12 % / Pacing % |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| ***Clair Obscur*** (`7a`, `9ecbc76`) | Async `1x_640` | `vk_off` | `24.25` | `24.79` | `18.28` | `83.0 / 123.4` | `198.6` | `49.5` | `1.3%` | `21.9` | `1.948` | `0%` / `0%` |
| ***Clair Obscur*** (`7a`, `9ecbc76`) | Async `1x_640` | **`vk_auto` (r36)** | **`23.95`** | **`24.53`** | **`23.09`** | **`45.6 / 59.9`** | **`129.9`** | **`50.8`** | **`1.7%`** | **`2.21`** | **`1.957`** | **`98.8%`** / `0%` |
| ***Clair Obscur*** (`7a`, `9ecbc76`) | Async `1x_640` | **`dx12_overlap`** | **`24.52`** | **`24.92`** | **`23.39`** | `42.9 / 78.4` | **`124.9`** | `50.7` | `1.0%` | `2.65` | **`1.946`** | `n/a` / `before` |
| ***Clair Obscur*** (`7b` 150 s, `9ecbc76`)* | Async `1x_640` | **`vk_auto` (`bo=0`)** | `24.28` | `24.39` | **`23.67`** | **`45.8 / 59.5`** | **`130.1`** | `50.3`* | **`1.7%`** | **`2.23`** | `1.960` | **`99.7%`** / `0%` |
| ***Clair Obscur*** (`7c`, `9ecbc76`) | Sync `1x_384` | `vk_off` | `22.76` | `22.01` | `21.65` | `37.9 / 80.1` | `132.5` | `99.8` | `30.7%` | `n/a` | `2.075` | `0%` / `0%` |
| ***Clair Obscur*** (`7c`, `9ecbc76`) | Sync `1x_384` | **`vk_auto` (r36)** | **`23.82`** | **`24.20`** | **`23.71`** | **`13.9 / 19.1`** | **`120.2`** | **`59.4`** | **`3.7%`** | `n/a` | **`1.874`** | **`98.9%`** / `0%` |
| ***Clair Obscur*** (`7c`, `9ecbc76`) | Sync `1x_384` | **`dx12_sync`** | **`25.02`** | **`25.29`** | **`24.80`** | **`11.8 / 13.9`** | **`74.2`** | **`56.9`** | **`3.0%`** | `n/a` | **`1.824`** | `n/a` / `before` |
| ***KCD II*** (gap, `2d7b72a`)† | Async `1x_640` | `r35 control` | `33.92` | `34.30` | `24.68` | `87.3 / 169.7` | `252.9` | `63.1` | `41.9%` | `38.1` | `1.446` | `0%` / `0%` |
| ***KCD II*** (gap, `2d7b72a`)† | Async `1x_640` | **`r36 vk_off (shed)`** | **`42.86`** | **`42.58`** | **`32.04`** | **`70.1 / 109.7`** | **`168.9`** | **`42.5`** | **`14.0%`** | **`26.0`** | **`1.160`** | `0%` / **`79.0%`** |
| ***KCD II*** (gap, `2d7b72a`)† | Async `1x_640` | **`r36 vk_auto`** | **`43.13`** | **`42.71`** | **`31.83`** | **`69.9 / 108.3`** | **`163.1`** | **`42.4`** | **`13.7%`** | **`25.8`** | **`1.161`** | `3.7%` / **`88.9%`** |
| ***KCD II*** (gap, `2d7b72a`)† | Async `1x_640` | **`dx12_overlap`** | **`44.01`** | `42.26` | **`36.41`** | **`49.1 / 70.3`** | **`116.5`** | **`41.7`** | **`7.3%`** | **`10.9`** | `1.192` | `n/a` / `before` |

*\*In 4×150 s sustained `7b` (`9ecbc76`), `vk_auto` held `99.7%` DX12 share, `0` backoffs, `0` re-probes, and `gap_p99 −1.35 ms`; with N=4 (df=3) wide CIs, `gap95` grazed the 3.0 ms limit (`+1.61 [+0.01, +3.22] ms`, `REGRESSED`) and `dispFPS` / `game_fps` / `J/disp` were `INCONCLUSIVE`.*
*†KCD II live arms ran on `2d7b72a` with explicit `--vk-contend-shed-flow` and `--vk-pace-before-capture auto` flags matching r36's promoted defaults; post-`e27fa35` DX12 foveate-area live KCD II retest is deferred to the next KCD II session (in Clair Obscur, `e27fa35` passed `game_fps`/`dispFPS`/`fresh_s`/`J/disp` within `NO MEANINGFUL LOSS`, with `gap95 +1.89 [+0.60, +3.18] ms` `REGRESSED` by `0.18 ms`).*

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Defaults:** `Auto → DX12 Overlap` (DX12 overlap scheduler untouched), `1x_640` preset, Windows Vulkan `--vk-dx12-input auto` (`copy`, `4 ms` draw wait; `--vk-dx12-input off` for Pure Vulkan), `--vk-contend-shed-flow` ON, `--vk-pace-before-capture auto` (O(1) `w=240`) ON, `--foveate-area` ON, `--dx12-foveate-area` ON (`--no-*` opt-out for every default).
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Checks:** **4/4 `--verify-*` parity self-checks PASS** (`0` ION diffs), **20/20 unit + Adreno hardware tests PASS** (including O(1) stats microbench, runtime pacing toggle, and DX12 area box parity/shimmer), and **`scripts.verify_project_health` PASS** (zero bundled weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r35 drop straight in with **no reconversion required**.
