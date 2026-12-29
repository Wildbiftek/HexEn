# HexEn r35 · True Clock

[Download r35 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261228-r35) · [Keep r34 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261228-r34)

```text
  // HEXEN R35 · TRUE CLOCK              [168 LIVE AC ARMS | 2 ENGINES | 0 FAULTS]
  ────────────────────────────────────────────────────────────────────────────────
   EARLY NPU PICKUP [UE5 ]  ████████████   2.63 ms P50  | -56.7 ms AGE95 | 7/7 PASS
   GPU END-STAMP    [X2-90] ████████████  18,878/18,878 | 100.0% HW CLK  | 0 FALLBK
   SELF-BACKOFF V2  [AUTO]  ████████████  CLAIR 99.7%   | KCD2 AUTO->OFF | <=2.4%
   PACE-BEFORE-CAP  [FLAG]  ████████████  KCD2 +2.77FPS | -37.7 ms AGE95 | OPT-IN
   FIXED PASS GATES [R35 ]  ████████████  3%/3ms/5ms    | NO NOISE WAIVR | HONEST
  ────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (default) | Windows Vulkan: --vk-dx12-input auto (w=4ms)
```

**No mirages. No late stopwatches. Feed Hexagon V81 the instant Adreno finishes, time every job on the real GPU clock, and judge every change against fixed limits.**

In **r35 · True Clock**, we hunted down two silent bugs hidden in r34's Vulkan telemetry, ran **168 live AC arms** across **Unreal Engine 5** (*Clair Obscur: Expedition 33*) and **CryEngine** (*Kingdom Come: Deliverance II*) with PresentMon display confirmation active (`0` Vulkan faults, `0` DX12 timeouts), and calibrated `--vk-dx12-input auto` strictly on true GPU-timestamped measurements:

1. **Early NPU Ignition (`bb885bb`) — `2.63 ms` Pickup, Matching DX12 Overlap:**
   - r34 armed the DX12 NPU observer *after* `vkWaitForPresent2KHR`, delaying Hexagon V81 pickup from `2.7 ms` to `6.8 ms`.
   - r35 arms the DX12 observer at the **very top of `present()` before `vkWaitForPresent2KHR`** (single `(sharedPickup, delivered)` pair per frame, present-thread-only `Slot` writes, early-return lease safety, verified across 6 `fifo_wait2` delayed-present cases on Adreno X2-90).
   - **Live *Clair Obscur* Async `1x_640` (`7a`, 6×30 s, `vk_on` vs `vk_off`):** **`PRIMARY GATE: PASS` (7/7 primary!)** — `npu_pickup_p50` drops from `22.58 ms` to **`2.63 ms`** (`<= 3.5 ms` target; identical to DX12 Overlap's `2.62 ms`), `fresh/s` jumps `+3.80` (`19.72 → 23.64/s`), `age95` plunges **`−56.71 ms`** (`120.8 → 62.5 ms`, beating DX12 Overlap's `76.8 ms`), confirmed `cAge95` drops **`−60.37 ms`** (`196.4 → 133.3 ms`), and `gap95` is **`+0.09 [−1.69, +1.86] ms`** (`NO MEANINGFUL LOSS`).
2. **True GPU End-Timestamp DX12 Timer (`c49f5cf`) — 100.0% Hardware Clocked on Adreno X2-90:**
   - Replaced first-look CPU timing (which got polluted by `vkWaitForPresent2KHR` waits and falsely reported `24.6 ms` in r34!) with `queue_->GetClockCalibration()` GPU end-timestamps (`<= ±0.06 ms` drift across 0/8/15/20 ms hold-backs on Adreno X2-90), excluding any post-wait fallback from `Dx12ServiceBackoff`, and applying the same post-wait guard to Pure Vulkan's `!drawClock` proxy fallback.
   - Across **18,878 live DX12 jobs** in both games' `7a`/`7b` runs, **100.0% (`18,878 / 18,878`)** used real Adreno GPU end-timestamps (`0` fallbacks).
   - **What the true clock revealed:** *KCD II*'s real `service_ms_p50` is only **`3.06 ms`** (not `8–12 ms`), yet its `service_ms_p95` is **`34.8 ms`** with **`14.3%–17.3%`** genuine `(late + busy) / submits` misses — and forcing DX12 input `on` in *KCD II* Async genuinely regresses `game_fps` (`−1.93`), `dispFPS` (`−2.17`), `fresh/s` (`−1.35`), and `J/disp` (`+0.10`), confirming `auto` should step aside to Pure Vulkan there.
3. **Two-Game Calibrated Self-Backoff & Bounded Re-Probing (`8ad2235`, `62b94e6`, `6f6472a`):**
   - Added explicit `Active / BackedOff / Reprobing` states with brief ~1.5 s re-probes (`30 s → 60 s → 90 s` escalation, `<= 5%` cumulative probe-duty cap).
   - Live *Clair Obscur* testing caught that adding a rolling `service p95 >= 15 ms` guard actually *increased* false trips (`12 → 36 trips/hr`) because brief ~1 s UE5 engine stutters (`gap = 65–76 ms`, `pw = 28–67 ms`) stall Vulkan and DX12 together with `0` late draws. Removing the `p95` trigger and setting **`window_size = 120`, `min_window_frames = 80`, `max_miss_rate = 9.5%`** cleanly separates *Clair Obscur* (`<= 7.5%` worst 120-frame spike across 23 minutes) from *KCD II* (`14.3%–17.3%` steady):
     - **Live *Clair Obscur* 7b (`6f6472a`, 4×150 s):** **`bo = 0`, `dx% = 99.7%` across 3/4 blocks** (7.5 continuous minutes, `11,678` submits, `pickup p50 = 2.83–2.98 ms`), plus 1 trip in `b1` during a genuine 5 s UE5 stall (`40` frames `> 40 ms`) that recovered cleanly on re-probe #1 (`fresh +2.50`, `age95 −36.3 ms`, `cAge95 −32.2 ms`, `dispFPS / game_fps / J/disp` `NO MEANINGFUL LOSS`; see `gap_p95` pacing note below).
     - **Live *KCD II* 7b (`d32c0e0`, 4×150 s):** **`auto chose off`** clockwork across 4/4 active-gameplay blocks (`bo=3, rp=2, recov=0`, `2.4%` bounded duty, `0/22` regressions), and cleanly exited to Pure Vulkan at `1.1%` under 29 FPS light load (`on/off = 1/1`).
4. **Opt-In `--vk-pace-before-capture` (`0a0e318`), Root-Cause of the `~27–29 ms` Wait Cliff & Option B:**
   - Added Async-only **`--vk-pace-before-capture`** (default **OFF**; responsive 10 ms sliced wait, zero WGC surface held during wait, zero double-waits in `present()`, newer-frame telemetry).
   - **Striking two-game split:** In *Clair Obscur* (`~25 FPS`), only `0.0–0.4%` newer frames arrived and `7d` went `INCONCLUSIVE` (`SoC +0.50 W`). In *KCD II* (`~33–35 FPS`, `47 ms` WSI wait pressure), `4.0–7.9%` newer frames arrived, `vk_dx12_service_p95` plunged `34.9 → 4.80 ms`, and `7d` **passed 7/7 primary** (`game_fps +2.77`, `fresh +2.10`, `age95 −37.7 ms`, `cAge95 −42.7 ms`, `gap95 −10.9 ms`). Kept **default OFF** under the two-game pass rule (flag ready for *KCD II* & r36 adaptive pacing).
   - **Solved the `~27–29 ms` wait cliff:** `fifo_wait2` waits for frame `N − 2`. At `26.1 FPS` (`2 × 38.3 ms = 76.6 ms`), `vk_auto`'s `~4 ms` extra `real_ptd_p95` (`78.1 → 82.3 ms`) pushed `pw > 5 ms` from `2.4%` to `5.3–6.2%`, crossing the 5% p95 cliff (`pw95 = 27.4 ms`, `gap95 +8.5 ms` in `7b`). Testing `fifo_wait3` (4 swapchain images, dropped) vs plain `fifo` (`wait=0`, 3 images) proved **`fifo`** cuts `gap95` by **`−8.57 ms`** (`55.3 → 48.3 ms`, **7/7 PASS vs `vk_off`**, `0` backoffs) at the cost of **`+18.1 ms` `real_ptd_p95`** (`80.8 → 102.0 ms`) and `2.6%` vs `0.6%` late draws. **`fifo_wait2` stays default** for tighter display latency, with `--vk-present-mode fifo` opt-in for lowest `gap95`.
5. **Fixed Pre-Declared Pass Gates, Symmetric Telemetry, WGC Lease Hardening & r34 Doc Audit (`7634c30`, `3a8db72`, `2100357`, `e56fb43`, `d32c0e0`):**
   - Replaced loose A/A noise waivers with fixed pre-declared limits (`game_fps` 3%, `gap_p95` 3 ms, `age_p95`/`cAge_p95` 5 ms, `J/disp` 3%, `dispFPS` 3%, `fresh/s` 3%; `INCONCLUSIVE` never passes); added symmetric DX12 `admission_wait` extraction (`"n/a"` for unmeasured fields) and `Single::Super640` (`1x 640+`) validity support.
   - Swept non-front finished WGC leases past stuck DX12 jobs in `retireLeases()` and deduplicated per-ticket cooldown counts (`tripDx12Cooldown()`).
   - Corrected r34 docs (`REQUIRE_FULL_SUBGROUPS_BIT` / `VUID-02759`, `"gap fixed"`, *KCD II* `"auto chose off"`, post-wait timer artifact, and *KCD II* Sync `game_fps` trade) and evaluated `1x 640+` on Hexagon V81 (`+8.0%` 16:10 / `+13.4%` 16:9 center HF, essentially zero live Sync cost).

---

## Live AC Scoreboard (Snapdragon X2 Elite Extreme, `2880×1800` HDR 120 Hz, AC, PresentMon)

Full per-arm tables, paired 95% CIs, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R35_VALIDATION_AND_FINDINGS.md](R35_VALIDATION_AND_FINDINGS.md).

| Game & Suite | Mode / Preset | Arm | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 (ms) | pickup p50 (ms) | pace95 (ms) | game FPS | J/disp | DX12 share |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| ***Clair Obscur*** (7a, `e56fb43`) | Async `1x_640` | `vk_off` | `19.72` | `82.1 / 120.8` | `196.4` | `54.6` | `22.6` | `0.00` (`after`) | `24.98` | `2.087` | `0.0%` |
| ***Clair Obscur*** (7a, `e56fb43`) | Async `1x_640` | **`vk_on`** | **`23.64`** | **`45.4 / 62.5`** | **`133.3`** | **`54.4`** | **`2.63`** | `0.01` (`after`) | `24.59` | `2.071` | `99.9%` |
| ***Clair Obscur*** (7b, `6f6472a`) | Async `1x_640` | **`vk_auto` (v2)** | **`24.42`** | **`44.5 / 77.3`** | **`154.0`** | `60.1`* | **`2.92`** | `27.38` (`after`) | `26.07` | `1.898` | **`99.7%`** |
| ***Clair Obscur*** (7a, `e56fb43`) | Async `1x_640` | **`dx12_overlap`** | `23.59` | `41.8 / 76.8` | **`120.1`** | **`51.3`** | `2.62` | `39.15` (`before`) | **`25.40`** | **`2.038`** | `n/a` |
| ***Clair Obscur*** (7c, `e56fb43`) | Sync `1x_384` | `vk_off` | `24.43` | `34.0 / 72.0` | `109.3` | `89.6` | `n/a` | `0.01` (`after`) | `25.60` | `2.011` | `0.0%` |
| ***Clair Obscur*** (7c, `e56fb43`) | Sync `1x_384` | **`vk_auto`** | **`25.30`** | **`14.4 / 17.6`** | **`84.2`** | **`58.1`** | `n/a` | `0.01` (`after`) | `25.34` | **`1.920`** | `98.8%` |
| ***Clair Obscur*** (7c, `e56fb43`) | Sync `1x_384` | **`dx12_sync`** | **`26.40`** | **`12.3 / 14.3`** | **`71.9`** | **`54.4`** | `n/a` | `28.85` (`before`) | **`26.53`** | **`1.867`** | `n/a` |
| ***KCD II*** (7a, `e56fb43`) | Async `1x_640` | `vk_off` | `23.87` | `87.0 / 168.8` | `251.4` | `63.4` | `38.2` | `48.80` (`after`) | `33.32` | `1.583` | `0.0%` |
| ***KCD II*** (7a, `e56fb43`) | Async `1x_640` | `vk_on` (forced) | `22.63` | `58.4 / 126.3` | `210.7` | `67.9` | `19.7` | `54.11` (`after`) | `31.58` | `1.660` | `95.5%` |
| ***KCD II*** (7b, `d32c0e0`) | Async `1x_640` | **`vk_auto` (`off`)** | `23.99` | `86.0 / 167.7` | `249.4` | `71.3` | `37.0` | `54.28` (`after`) | `33.95` | `1.485` | **`2.4%`** |
| ***KCD II*** (7a, `e56fb43`) | Async `1x_640` | **`dx12_overlap`** | **`36.03`** | **`49.6 / 71.9`** | **`116.1`** | **`41.3`** | **`12.2`** | `38.00` (`before`) | **`44.95`** | **`1.273`** | `n/a` |
| ***KCD II*** (7d, `e56fb43`) | Async `1x_640` | **`pace_before` ON** | **`25.14`** | **`76.0 / 132.7`** | **`212.6`** | **`57.9`** | **`26.4`** | `37.81` (`before`) | **`35.06`** | `1.589` | `8.5%` |
| ***KCD II*** (7c, `e56fb43`) | Sync `1x_384` | `vk_off` | `33.08` | `18.9 / 43.1` | `84.6` | `55.2` | `n/a` | `0.01` (`after`) | `43.03` | `1.494` | `0.0%` |
| ***KCD II*** (7c, `e56fb43`) | Sync `1x_384` | **`vk_auto`†** | **`39.90`** | `15.3 / 40.5` | `101.5` | **`45.2`** | `n/a` | `16.38` (`after`) | `40.05` | **`1.212`** | `99.3%` |
| ***KCD II*** (7c, `e56fb43`) | Sync `1x_384` | **`dx12_sync`** | `36.55` | **`12.6 / 15.2`** | **`54.1`** | `50.7` | `n/a` | `14.95` (`before`) | **`46.91`** | `1.374` | `n/a` |

*\*At `26.1 FPS`, `fifo_wait2` crosses the depth-2 `real_ptd_p95` boundary (`gap95 +8.5 ms` `REGRESSED` vs `vk_off`); `--vk-present-mode fifo` eliminates the cliff (`gap95 48.3 ms`, 7/7 PASS vs `vk_off`) while trading `+18.1 ms` `real_ptd_p95`.*
*†In KCD II Sync `1x_384`, `vk_auto` intentionally trades `−2.76` game FPS (`43.0 → 40.1`, `REGRESSED`) and `+13.4 ms` `cAge95` (`REGRESSED`) for 1:1 display lock: `+7.38` confirmed displayed FPS (`33.5 → 40.9`), `+6.86` fresh/s, `−10.8 ms` `gap95`, and `−0.30` J/disp.*

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Defaults:** `Auto → DX12 Overlap` (DX12 renderer untouched), `1x_640` preset, Windows Vulkan `--vk-dx12-input auto` (`copy`, `--vk-dx12-async-wait 4`; `--vk-dx12-input off` for Pure Vulkan), `--foveate-area` ON (`--no-foveate-area` opt-out), Vulkan `fifo_wait2` (`--vk-present-mode fifo` opt-in), `--vk-pace-before-capture` default OFF (opt-in flag kept).
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`).
- **Checks:** **4/4 `--verify-*` parity self-checks PASS**, **21/21 unit + WARP + Adreno hardware tests PASS**, and **`scripts.verify_project_health` PASS** (zero bundled weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r34 drop straight in with **no reconversion required**.
