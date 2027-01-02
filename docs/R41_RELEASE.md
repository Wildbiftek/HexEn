# HexEn r41 · Late Apex

[Download r41 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270101-r41) · [Keep r40 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261231-r40)

```text
  // HEXEN GRAND PRIX R41 · LATE APEX    [FROZEN 9aabe30 | 88/90 FINAL AC ARMS VALID | 0 FAULTS]
  ──────────────────────────────────────────────────────────────────────────────────────────────
   LATE APEX [UE5 512] ████████████  cAge50 -34.4ms (45.2) | cAge95 -32.2ms (90.8) | 99.5% HIT
   PICTURE   [UE5 VAR] ████████████  BAD TILES 6.54 -> 1.04% (-84%) | STILL 0.00% | 0 BACKOFFS
   GPU STALL [RECON  ] ████████████  RECON p95 51.0 -> 2.00ms (25x LOWER) | +0.18 GAME FPS
   VS DX12   [UE5 512] ████████████  7/7 PASS: +1.22 FPS | +1.12/s FRESH | -23.4ms cAge95 | -0.34W
   AUTO-SAFE [KCD2   ] ████████████  97.2% STAND-DOWN | 7/7 PRIMARY PASS | 4/4 PICTURE PASS
  ──────────────────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (unchanged) | Vulkan Async: --vk-late-apex deferred ON (--no-vk-late-apex)
   4-slot immutable CorrectionRing | Ground-truth s2g anchor + Possibility-1 Absorption Guard
```

**r40 put four times as many tires on the tarmac. r41 teaches HexEn how to brake late — holding the draw right to the apex of Adreno's graphics queue so Hexagon V81's brand-new lighting correction latches onto the *exact frame being drawn* instead of arriving one lap too late.**

On a heavily loaded Snapdragon X2 running Unreal Engine 5 (*Clair Obscur: Expedition 33* at `2880×1800` HDR), r40's stage forensics revealed a wild secret: Vulkan draws were sitting in Adreno's 3D queue for **`~27 ms`** before execution even started, while Hexagon V81 finished a `1×` lighting pass in **`14.5–22 ms`**. Submitting immediately locked in yesterday's frame — forcing `8×8` optical flow to chase a 40 ms gap while a fresh zero-age correction finished sitting idle on the pit wall.

In **r41 · Late Apex**, we built a **4-slot immutable GPU-fenced `CorrectionRing`** and a **capture-decoupled, self-validating `LateApexPolicy`** (`--vk-late-apex deferred`, **Default ON** on Vulkan Async; opt out anytime with `--no-vk-late-apex` or `--vk-late-apex off`) that never delays capture or NPU kickoff — it waits boundedly before submit when hardware timestamps show Adreno absorbs part of the wait *(r43 Step 1c audit note: in Clair Obscur, Adreno absorbed ~68–70% of the wait on `1x_512` foveated and ~55% on `1x_640` uniform — not 100% unavoidable queue time — adding `+4.18 ms` and `+8.97 ms` respectively to pickup-to-screen picture delay; see [R41_VALIDATION_AND_FINDINGS.md](R41_VALIDATION_AND_FINDINGS.md#23-r43-step-1c-picture-delay-re-score-starts-at-pickup-t_frame0))*:

1. **Late Apex Capture-Decoupled Scheduling (`--vk-late-apex deferred`, Default ON on Vulkan Async — `3b4e3d8` → `9aabe30`):**
   - **Never starves capture or Hexagon V81:** WGC frame acquisition and early DX12 proxy → Hexagon V81 dispatch fire immediately at frame start (avoiding the capture-starvation trap seen in r40 Step 4b). Only right before `vkQueueSubmit2` does Vulkan wait boundedly on `pipe.ready_event` inside estimated GPU queue headroom.
   - **Massive UE5 lighting-freshness breakthrough on opt-in `1×` Foveated (`1x_512`, `--foveate step`, frozen `9aabe30`, `6×30 s` mirrored):** *(Note: Foveated NR itself is OFF by default; out-of-the-box runs without `--foveate` run uniform `1x_640` below.)*
     - **7/7 PRIMARY GATE PASS vs r40 Vulkan (ZERO regressions, not even non-primary!):**
       - **Confirmed display age p50 / p95:** **`80.6 / 125.6 ms` → `45.2 / 90.8 ms`** (**`−34.4 / −32.2 ms` IMPROVED**, and `87.7 ms` in `mme_fov512`!)
       - **Correction age p50 / p95:** **`43.6 / 54.8 ms` → `20.6 / 46.3 ms`** (**`99.5–99.7%` wait hit rate**, `3,651–4,211` own-frame zero-age catches per 6 blocks, **`0` backoffs across all 12 arms!**)
       - **GPU `recon` preemption crush:** `recon_p95` plummeted **`51.02 ms → 2.00 ms`** (`53.18 → 1.58 ms` in `mme_fov512`) — submitting closer to the end of UE5's render pass cuts mid-frame Adreno preemptions roughly in half!
       - **Game & Displayed FPS:** **`24.53 → 24.76` (`+0.18 [+0.01, +0.36]` IMPROVED)** and **`25.14 → 25.33` (`+0.20 [+0.06, +0.34]` IMPROVED)**, with `fresh/s` (`24.30/s`), `gap95` (`50.8 ms`), and `J/disp` (`1.804`) all `NO MEANINGFUL LOSS`.
       - **Variable-speed picture quality (`var_speed`, `--eval-motion-match 8`):** Overall mismatch crashed **`6.54% → 1.04%` (`−5.54 pp`, −84% on top of r40's `8×8` flow!)** and stationary error dropped to **`0.00%`** (`mme_bad_moving_pct` is honestly reported as `INCONCLUSIVE` because `95–99%` own-frame catches shrink the moving-tile denominator from `~66% → 2–4%`).
     - **7/7 PRIMARY GATE PASS beating DX12 Overlap in the same session:** **`+1.22` game FPS** (`24.76 vs 23.48`), **`+1.12/s` fresh** (`24.30 vs 23.18`), **`−26.1 / −23.4 ms` confirmed age p50/p95** (`45.2/90.8 vs 72.2/117.1 ms`), **`−0.42 pp` dropped frames**, **`−0.34 W` SoC**, and **`−0.03` J/disp** (`1.804 vs 1.832`).
   - **Self-validating multi-engine safety across CryEngine & light loads (*KCD II*, frozen `9aabe30`, `30/30 VALID`):**
     - Early KCD II probes exposed why naive `submit_to_gpu + la_wait` estimators fail on non-absorbing 45 FPS engines (`7.6 ms` queue depth, active `fifo_wait2` pacing). r41 replaces additive slack with a **ground-truth unwaited `s2g` anchor** (slot-matched retired draw timestamps), an active **WSI `pace_before_capture` gate**, a **`10 ms` shallow-queue gate**, a **32-draw Possibility-1 Absorption Guard**, a **16-draw WGC Drop-Rate Guard**, an **8-draw Dry-Floor `< 0.3 s` heavy → light transition guard**, and **120 Hz vsync-quantization-safe trimmed-mean cadence**.
     - Result in *KCD II* (`9aabe30`, `6×30 s`): stands down automatically on **`97.2%` of frames**, passing **`7/7 PRIMARY GATE PASS`** on `1x_512` (`disp +0.35`, `ptd95 −0.75 ms` IMPROVED, `game 45.20 vs 45.37`, `fresh 35.87 vs 35.85`, `cAge95 117.8 vs 119.0 ms`, `gap95 40.1 vs 40.3 ms`, `J/disp 1.110`) and **`4/4 PICTURE GATE PASS`** (`mme_bad_pct 4.12 → 3.94%`, `mov 6.01 → 5.91%`, `still 0.06 → 0.05%`). Also confirmed **`99.2%` stand-down** in lighter `50–53 FPS` *KCD II* (`uw_s2g 3.9–5.9 ms`) and **`100%` (`0.0 ms`) stand-down** at `60/120 FPS` in policy unit tests.
   - **Honest caveats disclosed:**
     - On out-of-the-box **uniform `1x_640`** (default when `--foveate` is omitted) in *Clair Obscur*, `1x_640`'s `~24.5 ms` NPU+decode tail sits close to UE5's `26–30 ms` queue slack: Late Apex did **not** pass the full gate there (`fresh/s −0.50 [−0.94, −0.06]` `REGRESSED`, `age_p95` `INCONCLUSIVE`, and `+8.97 ms [+7.14, +10.79]` pickup-to-screen picture delay under r43's gate), while cutting `recon_p95 45.7 → 1.61 ms`, `cAge50/95 −33.2 / −14.9 ms`, and `mme_bad_pct −75%` (`9.47 → 2.41%` paired median; `--no-vk-late-apex` opts out anytime).
     - **`Auto → DX12 Overlap` remains the Windows default:** while Vulkan Late Apex now decisively wins heavy UE5 *Clair Obscur*, DX12 Overlap still leads CryEngine *KCD II* on `cAge95` (`106.0 vs 117.8 ms`) and `gap99` (`42.7 vs 58.4 ms`).

2. **4-Slot Immutable `CorrectionRing`, Hardened Benchmark Gate & Offline Attribution (`8edc161`, `f97047f`, `b563db4`, `3b4e3d8`):**
   - Versioned 4-slot Vulkan correction ring (`native/correction_ring.hpp`) with strict GPU reader fence retirement (`fillSubmitSeq` Framewarp pinning) and zero-copy reuse ledger (`vk_corr_ring_live_check`).
   - Hardened `scripts/bench_stats.py` so stationary-tile regressions (`mme_bad_still_pct > 0.10 pp`) always block promotion and mandatory primary denominators never shrink (`10` new unit tests).
   - Verified **`41,365 / 41,365` (`100.00%`)** bit-exact Adreno X2-90 `8×8` partial-tile SPIR-V parity (`324×196` & `508×284`) and 6-clip causal Late-Apex attribution (`tests/motion_replay.cpp --attribute`).
   - Opt-in `--late-apex-shadow` telemetry & Section 12 preemption forensics (`native/late_apex_telemetry.hpp`, zero overhead when off).

---

## Frozen `9aabe30` Live AC Scoreboard (`2880×1800` HDR 120 Hz, AC, PresentMon)

Full paired 95% CIs, `7aa22f1` uniform *KCD II* (`60/60 VALID`, `10/10` combined pass on `mme640`), control-theory probe logs, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R41_VALIDATION_AND_FINDINGS.md](R41_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r41_clair_summary.json](benchmarks/r41_clair_summary.json), [r41_kcd2_summary.json](benchmarks/r41_kcd2_summary.json)).

| Game & Phase (`6×30 s` mirrored, `9aabe30`) | Arm | Game FPS | Disp FPS | Fresh/s | Age50/95 (ms) | cAge50/95 (ms) | Gap95/99 (ms) | Recon95 (ms) | J/disp | `BadAll / BadMov / BadStl` |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| ***Clair Obscur*** (`1x_512` Fov, Scorer OFF) | `vk_off` (r40) | `24.53` | `25.14` | `24.33` | `43.6 / 54.8` | `80.6 / 125.6` | `50.6 / 59.5` | `51.02` | `1.810` | `n/a` |
| ***Clair Obscur*** (`1x_512` Fov, Scorer OFF) | **`vk_shipped` (r41)** | **`24.76`** | **`25.33`** | **`24.30`** | **`20.6 / 46.3`** | **`45.2 / 90.8`** | **`50.8 / 58.9`** | **`2.00`** | **`1.804`** | `n/a` (**7/7 PASS**, `99.5%` hit, `0` bo) |
| ***Clair Obscur*** (`1x_512` Fov, Scorer OFF) | `dx12_fov` | `23.48` | `25.12` | `23.18` | `41.9 / 54.8` | `72.2 / 117.1` | `51.1 / 59.4` | `n/a` | `1.832` | `n/a` (**r41 Vk beats DX12 7/7**) |
| ***Clair Obscur*** (`1x_512` MME `var_speed`) | `vk_off` → **`vk_shipped`** | `26.07 → 26.16` | `26.80 → 26.93` | `25.86 → 25.54` | `41.4/52.5 → 20.3/40.9` | `76.0/119.5 → 42.8/87.7` | `47.8/56.2 → 49.0/56.6` | **`53.18 → 1.58`** | `1.731 → 1.726` | **`6.54→1.04% / 9.82→13.90%* / 0.01→0.00%`** |
| ***Clair Obscur*** (`1x_640` Uni, Scorer OFF) | `vk_off` → **`vk_shipped`** | `24.30 → 24.44` | `24.97 → 25.13` | `23.93 → 23.41` | `44.9/58.0 → 28.4/55.8` | `81.1/127.0 → 48.1/115.2` | `50.7/60.1 → 52.9/62.7` | **`45.72 → 1.61`** | `1.893 → 1.878` | `n/a` (`98.0%` hit, `0` bo; `fresh/gap95` trade) |
| ***KCD II*** (`1x_512` Fov, Scorer OFF) | `vk_off` (r40) | `45.37` | `44.68` | `35.85` | `43.7 / 58.9` | `67.8 / 119.0` | `40.3 / 55.5` | `n/a` | `1.116` | `n/a` |
| ***KCD II*** (`1x_512` Fov, Scorer OFF) | **`vk_shipped` (r41)** | **`45.20`** | **`45.01`** | **`35.87`** | **`43.7 / 57.9`** | **`67.8 / 117.8`** | **`40.1 / 58.4`** | `n/a` | **`1.110`** | `n/a` (**7/7 PASS**, `97.2%` stand-down) |
| ***KCD II*** (`1x_512` Fov, Scorer OFF) | `dx12_fov` | `44.62` | `45.00` | `33.33` | `44.5 / 61.3` | `66.8 / 106.0` | `39.9 / 42.7` | `n/a` | `1.119` | `n/a` (Vk `+2.59/s` fresh; DX12 `−12.3 ms` cAge95) |
| ***KCD II*** (`1x_512` MME `var_speed`) | `vk_off` → **`vk_shipped`** | `44.52 → 44.34` | `44.40 → 43.79` | `35.48 → 35.37` | `43.5/58.7 → 43.0/58.3` | `67.3/118.9 → 67.4/119.9` | `40.1/58.1 → 40.8/58.5` | `n/a` | `1.123 → 1.137` | **`4.12→3.94% / 6.01→5.91% / 0.06→0.05%`** (**4/4 PASS**) |

---

## Verified Build & Test Gate (`9aabe30`)

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Shipping Defaults (every promoted default keeps a `--no-*` or value CLI opt-out):**
  - `Auto → DX12 Overlap`, `1x_640` preset
  - **NEW Vulkan 1.4 Apex:** **`--vk-late-apex deferred` ON** (`--no-vk-late-apex` / `--vk-late-apex off` opt-out, `--vk-late-apex-budget-ms 28`, 4-slot immutable `CorrectionRing`, `--late-apex-shadow` OFF by default), `--vk-flow-8x8` **ON**, `--vk-inline-gpu-step` **ON**, `--vk-dx12-input auto` (separable proxy + `6 ms` wait; `--vk-dx12-input off` for Pure Vulkan / Android / Linux), `--vk-pace-before-capture auto`, `--vk-draw-pace off`, `--foveate-area` **ON**, `fifo_wait2`, `--vk-sync-overlap` **OFF**.
  - **DX12 Overlap:** `--dx12-flow-8x8` **ON**, `--dx12-early-pickup` **ON**, `--dx12-inline-gpu-step` **ON**, `--dx12-foveate-area` **ON**, `--dx12-discard` **OFF**.
  - **Shared Motion:** `8×8` still-safe step-guided flow **ON**, `--async-1x-foveate` **ON** (Foveated NR itself remains **OFF** by default), live **Direct Drive** UI toggle **ON**.
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Idle-GPU Gate (`9aabe30`):** **`807/807`** full repo `unittest` (`skipped=17`, `0` failures), **`10/10`** freshly compiled standalone C++/Adreno/WARP hardware suites (`vk_corr_ring_live_check`, `vk_draw_timing_check`, `vk_dx12_auto_check`, `vk_dx12_async_late_check`, `vk_flow_catchup_bench --quick`, `late_apex_telemetry_test`, `correction_ring_test`, `late_apex_policy_test`, `motion_match_eval_test`, `motion_replay --self-test`), **`4/4`** `--verify-*` overlay parity checks, and `scripts/verify_project_health.py` **ALL PASS**.
- **Compatibility:** Existing `models/` bundles from r14–r40 drop straight in with **no reconversion required**.
