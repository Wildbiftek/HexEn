# GPU Feature Parity, Vulkan 1.4 Matched Sync & Look Presets — Unlocked AC Validation

**Host / Condition:** Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 Vulkan `1.4.351` (driver `32.0.187.1`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, **unlocked on AC power (`AC=1`, `79–80%`)**.
**Scope:** Live AC validation of commits `9b9add0..d1f20b6` (borderless auto-lock, DX12 Sync `ImageTuning`/Neural History/Split View/SDR default-on, GPU Neural X-Ray, Automatic Quality on DX12 & Vulkan, GPU Foveation across DX12 & Vulkan, Vulkan 1.4 Matched Sync, and live `wilsjo2` Look Presets + Tone/Structure).
**Harness:** `scripts/bench_overnight_ac.py` (with `TelemetrySampler` `SOC`/`GPU`/`NPU`/`SYSTEM` rails, strict zero-fallback assertions, and `--sync-player` for timed Matched Sync runs).

---

## 1. Unloaded `60 FPS` `2880×1800` Matched Sync: DX12 vs Vulkan 1.4 (Unlocked AC)

Target: `dx11_capture` `2880×1800` `60 FPS` HDR-FP16 & SDR-BGRA8 (`results/probes/overnight_ac_sync/summary.json`, `10/10` arms **PASS**, `0` DX11 fallbacks, `0` Vulkan faults, `100%` resident-guide draws).

| Arm (`2880×1800` 60 FPS Sync) | Format & Mode | Working Grid | Fresh/s | Age p50 / p95 (ms) | Gap p95 (ms) | Proxy `map` / Host p50 (ms) | Drained | QNN (ms) | GPU / SoC (W) | SoC J / fresh |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **DX12 Matched Sync** (ABBA mean) | HDR-FP16 + NH 50% | `1x_384` | `49.3` (`48.7 / 49.9`) | `19.2 / 22.2` | `22.3` | `8.60 / 10.13` | `76` | `8.9` | `0.66 / 11.78` | `0.239` |
| **Vulkan 1.4 Matched Sync** (ABBA mean) | HDR-FP16 + NH 50% | `1x_384` | **`57.0`** (`57.1 / 56.8`, **`+15.5%`**) | **`15.4 / 17.5`** (`−4.8 ms`) | **`19.8`** | **`4.77 / 10.06`** (`−3.83 ms`) | **`1`** | `8.9` | **`0.61`** / `13.37` | **`0.235`** |
| DX12 Matched Sync Uniform | HDR-FP16 | `1x_512` | `38.1` | `25.4 / 27.6` | `27.6` | `9.74 / 14.98` | `211` | `14.0` | `0.57 / 11.23` | `0.295` |
| DX12 Matched Sync **Foveated** | HDR-FP16 Step | `1x_512 → 1x_448` | **`43.5`** (`+14.2%`) | `22.1 / 24.7` (`−2.9 ms`) | `24.7` | `9.83 / 11.67` | `151` | **`10.7`** (`−3.3 ms`) | `0.64 / 11.51` | `0.265` (`−10.2%`) |
| Vulkan 1.4 Matched Sync Uniform | HDR-FP16 | `1x_512` | **`46.7`** (`+22.6%` vs DX12) | `20.6 / 24.2` | `24.2` | `5.05 / 14.81` | **`1`** | `14.0` | **`0.53`** / `12.82` | `0.275` |
| Vulkan 1.4 Matched Sync **Foveated** | HDR-FP16 Step | `1x_512 → 1x_448` | **`56.6`** (`+21.2%`, **`+30.1%` vs DX12**) | **`16.6 / 18.9`** (`−5.3 ms`) | **`20.8`** | **`4.88 / 11.39`** (`−4.95 ms`) | **`1`** | **`10.6`** (`−3.4 ms`) | `0.63 / 14.22` | **`0.251`** (`−14.9%` vs DX12 Unif) |
| DX12 SDR Matched Sync | SDR BGRA8 | `1x_384` | `52.6` | `18.0 / 20.4` | `20.6` | `8.41 / 9.49` | `34` | `8.9` | `0.68 / 11.73` | `0.223` |
| **Vulkan 1.4 SDR Matched Sync** | SDR BGRA8 | `1x_384` | **`56.0`** (`+6.5%`) | **`15.0 / 17.0`** (`−3.4 ms`) | **`19.8`** | **`4.98 / 9.51`** (`−3.43 ms`) | **`1`** | `8.9` | **`0.55`** / `12.36` | **`0.221`** |

**Key Finding:** Vulkan 1.4 Matched Sync cuts Sync proxy capture+readback latency (`map` p50) nearly in half (`8.4–9.8 ms → 4.7–5.1 ms`, `−3.4 to −5.0 ms`), keeping both `1x_384` (`14.8 ms`) and foveated `1x_512 → 1x_448` (`16.3 ms`) inside the `16.67 ms` 60 Hz frame budget (`1` drained frame vs `34–211` on DX12) while delivering lower Joules per fresh frame on every configuration.

---

## 2. Live *Clair Obscur: Expedition 33* (`2880×1800` HDR, Unlocked AC)

Target: *Clair Obscur: Expedition 33* (`2880×1800` Borderless HDR-FP16, GPU saturated at `~19.5 W`, `SoC ~50–53 W`; `results/probes/overnight_ac/summary_full_run1.json`, `7/7` Async GPU arms **PASS**, `0` DX11 CPU fallbacks, `0` Vulkan faults).

> **Scope & Repeated Mirrored Benchmark Note (Updated with 30 s ABBA AC Runs):**
> - **Async foveation applies only to `2×` mixed presets** (pass 1 foveated, pass 2 uniform so Async motion alignment and scene rejection keep a uniform output grid). The default **`1x_640`** Async preset gets nothing from foveation; `1×` foveation is Sync-only (`1x_512 → 1x_448` in Section 1 above).
> - The `2x_512_640` rows below replace the earlier r31 12 s single-order measurements with repeated **30 s/arm mirrored ABBA** runs on *Clair Obscur* (`results/probes/r32_live_ac/summary.json`, `36/36` arms **VALID** with PresentMon display confirmation, `0` fallbacks, `0` faults, warm SoC `~50–52 W`, `--thermal-relative-caps` OFF). In particular, r31's `−41.1 ms` Vulkan Async foveation gain did **not** reproduce (`94.0/131.8 → 94.5/137.1 ms`) and is withdrawn; a subsequent **r33 6-block `fifo_wait2`** live retest (`results/probes/r33_live_ac/summary.json`, `12/12 VALID`, `--foveate-area` ON) established the true Vulkan `2x_512_640` foveation gain at **`−11.4 ms` `age95` (`149.3 → 136.5 ms`), `−5.0 ms` `gap95` (`67.7 → 62.5 ms`), `−5.8 ms` pickup, and `−0.47 W` NPU** (`fresh_s` and `game_fps` within A/A noise).

### r33 6-Block Interleaved Live AC Calibration & Verification (`fifo_wait2`, `162` Arms)

Calibrated against 6-block A/A noise floors (`SDC95`: Async `fresh 1.62/s`, `age95 8.65 ms`, `cAge95 25.76 ms`, `gap95 4.68 ms`, `game_fps 1.14`; Sync `fresh 1.28/s`, `age95 6.51 ms`, `cAge95 19.69 ms`, `gap95 7.30 ms`, `game_fps 1.44`):

| Phase (`results/probes/r33_live_ac*`, 6×30 s/arm) | Comparison | Validity | Key Statistically Significant Deltas (95% CI & `>= SDC95`) |
|---|---|---:|---|
| `r33_dx12in_async_640` *(retest `77b011f`)* | `--vk-dx12-input auto` vs `off` (Async `1x_640`) | `18/18` | `fresh +3.11/s`, `age95 −43.3 ms`, `cAge95 −43.0 ms`, `pickup −19.5 ms`, `J/fresh −0.45`; `game_fps −0.53` (noise); trade-off `gap95 +6.35 ms` |
| `r33_dx12in_sync_384` *(retest `77b011f`)* | `--vk-dx12-input auto` vs `off` (Sync `1x_384`) | `18/18` | `fresh +1.53/s`, `age95 −52.8 ms`, `cAge95 −21.6 ms`, `gap95 −32.0 ms`, `disp +1.57 FPS`, `J/disp −0.17`; `game_fps +0.40` (noise); `0` regressions |
| `r33_wsi_async_640` | `fifo_wait2` vs `fifo_latest` (Async `1x_640`) | `18/18` | `drops −13.82%` (`14.1 → 0.2%`), `disp +3.09 FPS`, `J/disp −0.28`; `wait95 = 0.00 ms` |
| `r33_wsi_sync_384` | `fifo_wait2` vs `fifo_latest` (Sync `1x_384`) | `18/18` | `drops −4.24%` (`4.6 → 0.07%`), `fresh`/`age95`/`game_fps` within noise; `wait95 = 0.01 ms` |
| `r33_sync_overlap_320_384` | `--vk-sync-overlap` on vs off (`fifo_wait2`) | `18/18` | All primary metrics within noise (`0%` drops, `ov=287`, `gap95 +11.0 ms` directional) — kept opt-in |
| `r33_foveate_vk_512_640` | `2x_512_640` balanced vs off (`fifo_wait2`) | `12/12` | `age95 −11.4 ms`, `gap95 −5.0 ms`, `pickup −5.8 ms`, `NPU −0.47 W` (`cAge95 −17.6 ms` directional) |

#### Complete r33 `--vk-dx12-input` Breakdown (`off` vs `auto` vs `on`, `docs/benchmarks/r33_live_ac_dx12in_summary.json`)

Published with matching `(mode, preset)` A/A noise floors applied (`36/36 VALID`, `0` faults, `0` timeouts, `0` fallbacks):

| Arm (`fifo_wait2`, 6×30 s) | Fresh/s *(med)* | Age p95 (ms) | cAge p95 (ms) | Gap p95 (ms) | PM FPS | Game FPS | J/disp | DX12 Svc p50/p95 (ms) | Auto On/Off | PresentWait p95 (ms) | Acquire p95 (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Async `1x_640` `off` | `20.45` | `116.0` | `190.3` | `58.7` | `25.81` | `25.15` | `2.085` | `0.00 / 0.00` | `0 / 0` | `0.003` | `0.021` |
| Async `1x_640` `auto` | `22.34` | `77.7` | `156.9` | `65.5` | `24.98` | `24.51` | `2.150` | `1.54 / 4.09` | `1 / 0` | `28.290` | `0.144` |
| Async `1x_640` `on` | `22.21` | `78.3` | `163.7` | `66.9` | `25.12` | `24.50` | `2.138` | `1.57 / 4.82` | `0 / 0` | `30.072` | `0.087` |
| Sync `1x_384` `off` | `24.17` | `69.8` | `117.8` | `87.6` | `24.64` | `25.42` | `2.088` | `0.00 / 0.00` | `0 / 0` | `0.006` | `0.033` |
| Sync `1x_384` `auto` | `25.43` | `17.9` | `99.4` | `57.4` | `25.94` | `25.50` | `1.937` | `2.67 / 5.83` | `1 / 0` | `0.007` | `0.050` |
| Sync `1x_384` `on` | `26.46` | `17.9` | `101.6` | `55.1` | `27.00` | `26.53` | `1.873` | `2.67 / 5.83` | `0 / 0` | `0.007` | `0.054` |

*(Note: in Async `auto`/`on`, `present_wait_p95` jumped from `0.003 ms` in `off` to `28.29–30.07 ms` across blocks 2–6 while Sync remained `0.007 ms`; r34 Step 1a added per-frame `dx12_wait_ms` vs `present_wait_ms` vs `acquire_ms` logging and gap correlation, and Step 7a below resolves the exact cause.)*

### r34 6-Block Interleaved Live AC Validation (`Step 7a`, `docs/benchmarks/r34_live_ac_summary.json`)

Target: *Clair Obscur: Expedition 33* (`2880×1800` Borderless HDR-FP16, `120 Hz`, `AC=1`, `fifo_wait2`, warm SoC `~49–54 W`). Calibrated against same-session 6-block A/A noise floors (`SDC95`: **Async `1x_640`** — `fresh 2.85/s`, `age50 2.75 ms`, `age95 9.59 ms`, `cAge50 4.54 ms`, `cAge95 18.52 ms`, `ptd95 13.84 ms`, `gap95 12.93 ms`, `PM FPS 2.05`, `game_fps 1.88`, `J/disp 0.145`, `pw95 27.59 ms`; **Sync `1x_384`** — `fresh 1.22/s`, `age50 0.55 ms`, `age95 2.72 ms`, `cAge50 1.78 ms`, `cAge95 8.47 ms`, `ptd95 5.91 ms`, `gap95 3.68 ms`, `PM FPS 1.19`, `game_fps 1.13`, `J/disp 0.090`). All `90/90` arms across Runs 1–3 (`60` + `12` + `18`) were **VALID** with `0` Vulkan faults, `0` DX12 timeouts, and `0` cooldown fallbacks.

- **Root Cause of r33 Async `gap95` Regression (Step 1a Hypothesis Disproven):** Even with a `0 ms` non-blocking poll (`dx12_wait_max <= 0.11 ms`, `0` waits `> 5 ms`), `92.5%` (`672–704 / 727–749`) of Async frames fell back to `includeProxy` on `gfxQueue` concurrently with DX12 compute, pushing DX12 `service_p95` from `4.09 → 32.79 ms` and triggering `vkWaitForPresent2KHR` stalls on `225/227` (`99.1%`) long-gap frames (`gap95 52.15 → 69.19 ms`, `+16.68 ms` REGRESSED).
- **4 ms Bounded Async Draw Wait (`--vk-dx12-async-wait 4`, default):** A 3-block live sweep (`off / w0 / w4 / w8`) and 6-block × 30 s confirmation (`18/18 VALID`) showed `4 ms` achieves a **`99.0%` DX12 hit rate** (`3–10` late fallbacks per `666–754` frames, `0` timeouts, `0` cooldowns, `dx12_wait_max 4.44–6.40 ms`), drops `present_wait_p95` back to `0.004–0.006 ms` on `4/6` blocks (`28.70–29.81 ms` on `2/6` blocks, and `27.50 ms` on `1/6` `vk_off` blocks due to the 5% bimodal cadence cliff), restores the latency win (`age95 −36.6 ms`, `cAge95 −39.1 ms`), and reduces `gap95` delta to `+1.44 [−3.92, +6.79] ms` (*r35 audit correction:* `INCONCLUSIVE` under fixed `3 ms` non-inferiority limits, and `game_fps −1.10 [−2.32, +0.12]` is also `INCONCLUSIVE`, not a proven pass; additionally, r34 Run 3 predates Option 2 and r35's early observer / GPU timestamp fixes).

| Arm (`Clair Obscur`, `6×30 s`, `fifo_wait2`) | Fresh/s | Age p50 / p95 (ms) | cAge p50 / p95 (ms) | Gap p95 (ms) | ptd p95 (ms) | PM FPS (Drop%) | Game FPS | SoC / GPU / NPU (W) | J/disp | Pickup (ms) | DX12 Svc p50/p95 | dx12w95 / pw95 (ms) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Async `1x_640` `vk_off` *(Run 1, `w0` ctrl)* | `20.92` | `79.8 / 116.5` | `117.8 / 189.0` | `52.2` | `77.9` | `26.77` (`0.13%`) | `26.16` | `53.8 / 18.4 / 2.95` | `2.018` | `24.09` | `—` | `0.00 / 0.00` |
| Async `1x_640` `vk_auto` *(`0 ms` poll — FAIL)* | `21.44` | `46.7 / 112.4` | `103.5 / 189.0` | `69.2` | `104.7` | `25.91` (`0.00%`) | `25.36` | `52.7 / 18.3 / 2.94` | `2.037` | `6.03` | `3.84 / 32.79` | `0.00 / 30.74` |
| Async `1x_640` `vk_off` *(Run 3, `w4` ctrl)* | `19.11` | `79.6 / 122.6` | `119.6 / 196.6` | `60.6` | `85.3` | `25.32` (`0.00%`) | `24.75` | `53.2 / 18.3 / 2.83` | `2.080` | `23.00` | `—` | `0.00 / 0.00` |
| **Async `1x_640` `vk_auto` (`4 ms` wait — PASS)** | `21.79` | **`48.9 / 86.8`** | **`93.6 / 155.5`** | **`59.5`** | `87.8` | `24.59` (`0.14%`) | `24.03` | **`52.6` / `18.2`** / `2.82` | `2.149` | **`6.76`** | `1.59 / 5.83` | `3.07 / 0.01` |
| **Async `1x_640` `dx12_overlap` (Run 3 ctrl)** | **`22.50`** | **`43.9 / 76.8`** | **`78.4 / 123.5`** | **`53.7`** | **`71.5`** | `24.95` (`0.56%`) | `24.57` | `52.9 / 18.5 / 2.85` | `2.119` | **`3.12`** | `—` | `—` |
| Sync `1x_384` `vk_off` *(Run 1)* | `23.21` | `35.2 / 74.0` | `70.2 / 115.6` | `93.3` | `86.6` | `23.72` (`0.00%`) | `24.30` | `48.8 / 18.4 / 1.49` | `2.064` | `—` | `—` | `0.00 / 0.01` |
| **Sync `1x_384` `vk_auto` *(Run 1 — PASS)*** | **`25.27`** | **`14.3 / 17.4`** | **`42.0 / 90.8`** | **`56.6`** | **`70.7`** | **`25.76` (`0.00%`)** | `25.30` | `49.1 / 18.2 / 1.56` | **`1.898`** | `—` | `2.81 / 5.29` | `0.00 / 0.01` |
| **Sync `1x_384` `dx12_sync` *(Run 1 ctrl)*** | **`26.43`** | **`12.1 / 14.2`** | **`32.9 / 71.7`** | **`54.1`** | **`59.4`** | **`26.95`** (`0.40%`) | **`26.56`** | `49.7 / 18.7 / 1.60` | **`1.843`** | `—` | `—` | `—` |

**Default Recommendation from r34 Step 7a + Step 7b/c + Option 2 Confirmation + Step 4 (60 FPS Mode-8 synthetic ABBA):**
1. **Keep `Auto -> DX12 Overlap` (and DX12 Sync) as the Windows default** — confirmed across both engines and frame rates (see Step 7b/c below).
2. **Keep `--vk-dx12-input auto` ON for Windows Vulkan on X2** — now hardened with r34's `4 ms` bounded Async draw wait, wider `[34, 42] FPS` Tier-2 hysteresis + `5 s` Tier-2 FPS dwell, and Async `Dx12ServiceBackoff`. *r35 audit note:* in r34, *Clair Obscur* Async `gap95 (+1.44 [−3.92, +6.79] ms)` and `game_fps (−1.10 [−2.32, +0.12])` are `INCONCLUSIVE` under fixed limits; *KCD II* Async Option 2 represents **`auto` choosing Pure Vulkan** (`4.4–6.0%` DX12 active share in 30 s arms); and *KCD II* Sync traded **`game_fps −1.95 [−3.09, −0.81]` (`REGRESSED`)** for `+5.24 fresh/s`, `+6.04` confirmed FPS, and `−0.23 J/disp`. All of these are re-evaluated on the frozen r35 build with early NPU pickup and GPU-timestamped DX12 service timing.
3. **Snapdragon X1 (Step 7d — untested):** Real X1 hardware was unavailable during r34 validation; per user release decision, `--vk-dx12-input auto` and `--foveate-area` remain enabled without X1 gating (Pure Vulkan stays one flag away via `--vk-dx12-input off`, and `--no-foveate-area` opts out of area filtering).

### r34 Step 7b/c Live AC Validation — Second Engine & 40+ FPS Heavy Load (*Kingdom Come: Deliverance II*, `docs/benchmarks/r34_live_ac_kcd2_summary.json`)

Target: *Kingdom Come: Deliverance II* (CryEngine, `2880×1800` Borderless HDR-FP16, `120 Hz`, `AC=1`, `fifo_wait2`, heavy GPU load `21.4–22.4 W`, warm SoC `50–55 W`, `43–48 FPS` native). All **`66/66` baseline + `18/18` Option 2 confirmation arms VALID** (`0` Vulkan faults, `0` DX12 timeouts, `0` cooldown fallbacks). Calibrated against same-session 6-block A/A noise floors (`SDC95`: **Async `1x_640`** — `fresh 1.29/s`, `age50 1.57 ms`, `age95 5.76 ms`, `cAge50 11.39 ms`, `cAge95 9.44 ms`, `ptd95 9.08 ms`, `gap95 14.50 ms`, `PM FPS 1.26`, `game_fps 1.37`, `J/disp 0.053`, `pw95 10.68 ms`; **Sync `1x_384`** — `fresh 3.35/s`, `age50 0.58 ms`, `age95 1.73 ms`, `cAge50 2.91 ms`, `cAge95 5.66 ms`, `ptd95 5.26 ms`, `gap95 2.67 ms`, `PM FPS 3.30`, `game_fps 1.93`, `J/disp 0.160`).

| Arm (*KCD II* CryEngine, `6×30 s`, `fifo_wait2`) | Fresh/s | Age p50 / p95 (ms) | cAge p50 / p95 (ms) | Gap p95 (ms) | ptd p95 (ms) | PM FPS (Drop%) | Game FPS | SoC / GPU / NPU (W) | J/disp | Pickup (ms) | DX12 Svc p50/p95 | dxw95 / pw95 (ms) | On/Off (30 s) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Async `1x_640` `vk_off` *(pre-fix)* | `23.97` | `86.5 / 160.4` | `145.6 / 239.1` | `74.3` | `113.1` | `34.87` (`0.00%`) | `34.45` | `53.8 / 21.5 / 3.47` | `1.529` | `40.00` | `—` | `0.00 / 56.19` | `0 / 0` |
| Async `1x_640` `vk_auto` *(pre-fix — FAIL)* | `23.45` | `85.3 / 153.7` | `154.7 / 239.9` | `63.4` | `114.4` | `32.10` (`0.11%`) | `31.77` | `52.8 / 21.5 / 3.30` | `1.648` | `39.86` | `21.04 / 65.03` | `4.52 / 51.76` | **`9–11 / 8–10`** |
| Async `1x_640` `vk_on` *(pre-fix, no flap)* | `24.18` | `80.9 / 126.7` | `138.9 / 212.5` | `65.7` | `116.2` | `32.66` (`0.21%`) | `32.48` | `53.2 / 21.5 / 3.42` | `1.643` | `31.51` | `11.66 / 56.43` | `4.57 / 53.18` | `0 / 0` |
| Async `1x_640` `dx12_overlap` *(pre-fix ctrl)* | `36.55` | `48.8 / 70.4` | `74.9 / 114.6` | `40.5` | `57.3` | `44.03` (`0.16%`) | `45.69` | `55.1 / 22.1 / 4.41` | `1.243` | `12.14` | `—` | `—` | `—` |
| Async `1x_640` `vk_off` *(Option 2 run)* | `30.27` | `81.3 / 139.1` | `126.0 / 203.0` | `43.8` | `86.2` | `41.84` (`0.00%`) | `41.54` | `53.6 / 21.6 / 3.92` | `1.270` | `33.44` | `—` | `0.00 / 37.02` | `0 / 0` |
| **Async `1x_640` `vk_auto` *(Option 2 — PASS)*** | **`30.64`** | `82.5 / 132.3` | `124.8 / 191.8` | **`43.8`** | `85.0` | **`42.33`** (`0.09%`) | **`42.09`** | `53.7 / 21.6 / 3.98` | **`1.270`** | `35.52` | `4.28 / 34.31` | `4.79 / 36.39` | **`1–2 / 1–2`** *(bo=1)* |
| **Async `1x_640` `dx12_overlap` *(Option 2 ctrl)*** | **`39.80`** | **`48.9 / 72.9`** | **`71.1 / 93.8`** | **`27.2`** | **`30.7`** | **`44.71`** (`0.12%`) | **`43.80`** | `54.1 / 21.8 / 4.58` | **`1.210`** | **`13.33`** | `—` | `—` | `—` |
| Sync `1x_384` `vk_off` | `34.29` | `18.6 / 42.3` | `39.7 / 91.2` | `54.8` | `62.9` | `34.91` (`0.00%`) | `43.15` | `50.9 / 22.0 / 1.93` | `1.461` | `—` | `—` | `0.00 / 0.01` | `0 / 0` |
| **Sync `1x_384` `vk_auto`** | **`39.53`** | `15.2 / 34.2` | `32.0 / 95.3` | **`46.1`** | `70.8` | **`40.95` (`0.00%`)** | `42.03` | **`50.2 / 21.4`** / `2.17` | **`1.229`** | `—` | `3.90 / 12.23` | `0.00 / 12.73` | `1–2 / 0–1` |
| **Sync `1x_384` `dx12_sync` (ctrl)** | `37.63` | **`12.2 / 14.5`** | **`23.7 / 50.0`** | `49.4` | **`38.2`** | `38.06` (`0.36%`) | **`47.34`** | `51.0 / 22.2 / 2.04` | `1.335` | `—` | `—` | `—` | `—` |

- **Key CryEngine + Option 2 Findings (Updated in r35 Audit):** (1) Pre-fix `vk_auto` Async flapped `18–21×/30 s` across CryEngine's `25 ms` (`40 FPS`) median interval and regressed `game_fps −2.65` / `PM FPS −2.79` / `J/disp +0.12` (even steady `vk_on` lost `−2.41` game FPS with `5.3–10.3%` late-draw fallbacks; *correction:* r34's `11.7–24.6 ms` reported `svc50` was inflated by the post-present-wait first-look timer bug fixed in r35 — on zero-wait `kcd2_a_vk_on_b4`, real `svc50` was `7.89 ms`, not `24.6 ms` saturation); (2) **Option 2** (wider `[34, 42] FPS` Tier-2 deadband, `5 s` Tier-2 FPS dwell, smoother `alpha=0.10` harmonic FPS EWMA, plus Async `Dx12ServiceBackoff`) triggered on `6/6` blocks (`54–74` probe submits = `4.4%–6.0%` of frames, `on/off = 1/1` on `5/6` blocks, `0` busy skips) — meaning **`auto` chose Pure Vulkan** for `94–96%` of each 30 s arm because the `45 s` backoff exceeded the arm, matching `vk_off` (`game_fps +0.60`, `PM FPS +0.73`, `J/disp −0.02`) rather than proving DX12 input ran regression-free in *KCD II* Async; (3) In *KCD II* Sync `1x_384`, `vk_auto` delivered `+5.24 fresh/s`, `+6.04` confirmed FPS, `−8.7 ms` `gap95`, and `−0.23 J/disp`, **trading off `game_fps −1.95 [−3.09, −0.81]` (`REGRESSED`, `43.15 → 42.03` med / `41.20` mean)**; (4) **DX12 Overlap still leads Async decisively** (`fresh 39.80 vs 30.64/s`, `cAge95 93.8 vs 191.8 ms`, `gap95 27.2 vs 43.8 ms`, `game_fps 43.80 vs 42.09`, `J/disp 1.21 vs 1.27`), and `dx12_sync` leads Sync latency & game FPS (`cAge95 50.0 vs 95.3 ms`, `game_fps 47.34 vs 42.03`), confirming `Auto -> DX12 Overlap` as the Windows default.

| Arm (*Clair Obscur* Async HDR, 30 s Mirrored ABBA) | Renderer | Grid (Selected → Working) | Fresh/s *(med, spread)* | Age p50 / p95 (ms) | Gap p95 (ms) | Game FPS *(med)* | PM Conf FPS (Drop%) | GPU / NPU / SoC (W) |
|---|---|---|---:|---:|---:|---:|---:|---:|
| DX12 Async `2x_512_640` Uniform | DX12 Overlap | `2x_512_640` | `18.09` (`16.88..19.30`) | `81.9 / 111.7` | `65.6` | `21.86` | `22.14` (`0.7%`) | `16.9 / 3.8 / 50.9` |
| **DX12 Async `2x_512_640` Foveated** | DX12 Overlap | `2x_512_640 → 2x_384_640` | `17.52` (`16.67..18.37`) | **`60.2 / 97.3`** (**`−21.7 / −14.4 ms`**) | `65.0` | `21.94` | `22.30` (`0.4%`) | `16.8 / 3.2 / 49.9` (`−1.0 W`) |
| Vulkan Async `2x_512_640` Uniform | Pure Vulkan 1.4 | `2x_512_640` | `20.84` (`19.81..21.88`) | `94.0 / 131.8` | `65.2` | `22.50` | `19.63` (`14.7%`) | `16.6 / 3.7 / 51.2` |
| **Vulkan Async `2x_512_640` Foveated** | Pure Vulkan 1.4 | `2x_512_640 → 2x_384_640` | `18.09` (`16.53..19.65`) | `94.5 / 137.1` | `67.7` | `21.52` | `18.55` (`15.4%`) | `16.3 / 3.0 / 49.8` (`−1.4 W`) |
| DX12 Async `2x_512_640` Bal (`--thermal-relative-caps` OFF → ON) | DX12 Overlap | `2x_512_640 → 2x_384_640` | `18.97 → 19.33` | `60.6/85.3 → 70.4/101.9` (`+16.6 ms` p95) | `58.9 → 59.2` | `24.63 → 24.63` | `25.05 → 25.03` | `51.87 → 51.58 W` (**`+0.29 W` saved < 2 W → default reverted OFF**) |
| Vulkan Async `2x_512_640` Bal (`--thermal-relative-caps` OFF → ON) | Pure Vulkan 1.4 | `2x_512_640 → 2x_384_640` | `21.76 → 20.45` | `87.4/125.4 → 88.7/131.1` (`+5.7 ms` p95) | `60.8 → 61.7` | `24.17 → 24.20` | `21.06 → 20.77` | `52.35 → 52.10 W` (**`+0.25 W` saved < 2 W → default reverted OFF**) |
| **Vulkan GPU Neural X-Ray (`heatmap`)** *(12 s r31 check)* | Vulkan 1.4 Apex | `1x_640` | `20.6` | `80.0 / 173.3` | `58.4` | `25.8` | — | `19.5 / 2.6 / 49.5` |
| **DX12 GPU Neural X-Ray (`delta`)** *(12 s r31 check)* | DX12 Overlap | `1x_640` | `21.8` | `54.2 / 78.5` | `53.1` | `28.3` | — | `19.0 / 3.1 / 50.0` |
| **Vulkan Cinematic Look + Auto Quality** *(12 s r31 check)* | Vulkan 1.4 Apex | `1x_640 → 1x_512` (auto) | `15.3` | `71.7 / 138.3` | `66.6` | `24.6` | — | `19.6 / 1.9 / 49.2` |

*(Confirmed `p3_vk_cinematic_auto` applied exact `wilsjo2` Cinematic values: `nr_tone = 0.80`, `nr_structure = 0.50`, `image = {lighting: 108, color: 100, detail: 100, highlights: 25}`, and `GpuPresetHysteresis` held `1x_512` stably on Vulkan with `0` oscillation or CPU fallbacks.)*

---

## 3. Offscreen Parity Self-Checks (Final r34 Binary)

- `--verify-sync-selfcheck` (DX12 HDR Matched Sync): **PASS** (`worst_rms = 0.000406`, `worst_max = 0.005859`).
- `--verify-sync-sdr` (DX12 SDR Matched Sync): **PASS** (`worst_rms = 0.000240`, `worst_max = 0.003922`).
- `--verify-vk-selfcheck` (Vulkan 1.4 Apex + ION Coherency): **PASS** (`hdr/sdr/degraded_max_err = 0.0`, `ion_coherency.verified_mismatches = 0`).
- `--verify-vk-sync` (Vulkan 1.4 Matched Sync HDR, SDR, Foveated `512→448`, Super-Foveated `640→800`, `--foveate-area` + `split4`, and 6-frame overlap): **8/8 PASS** (`hdr_foveated_640_to_800 rms=0.000349`, `hdr_foveated_area_640_to_800 proxy_rms=0.000181`, `0` ION diffs, `< 1` FP16 ULP).

---

## 4. r35 Offline Hardware Findings: Sporadic `~29 ms` Wait Root Cause & `1x 640+` Evaluation

### Sporadic `~29 ms` `vkWaitForPresent2KHR` p95 Root Cause (Audited Across 330 Saved r33/r34 Sessions)

Frame-by-frame QPC analysis of `present_join` across `r33_live_ac`, `r34_live_ac_w4`, and `r34_live_ac_kcd2_opt2` isolates the exact mechanism:

1. **Bimodal 5% Percentile Cliff, NOT DX12 Input or Framewarp:** The wait distribution under heavy Node-0 GPU contention is bimodal: Mode 1 (`0.00–0.01 ms`, frame `i-2` already retired) and Mode 2 (`27–38 ms`, waiting on frame `i-2`'s Adreno Node-0 draw + DWM scanout retirement). It occurs identically with `fills = 0` and with DX12 input OFF (`r33` `aa_a_arm1/2` 11/12 blocks `23.5–31.4 ms`; `r34_a_vk_off_b3` `50/849 = 5.9%` → `27.50 ms` vs `b5` `35/724 = 4.8%` → `0.01 ms`; *KCD II* `r34_a_vk_off` `20.3%–29.9%` → `36.1–49.4 ms` in 6/6 blocks) as well as ON (`r34_a_vk_auto_b5/b6` `6.1%/6.8%` → `28.70/29.81 ms` vs `b3` `4.2%` → `0.01 ms`).
2. **Game Frame Cadence Controls the Mode-2 Fraction:** At `~25 FPS` (*Clair Obscur* Async), normal 2-frame spacing `pre_dt2 ≈ 76–85 ms` exceeds frame `i-2` retirement (`~35–65 ms`), except on the `3%–7%` of frames preceded by a short WGC arrival interval (`prev_dt1 = 4.7–21 ms`, compressing `pre_dt2` to `40–58 ms`). Crossing `5.0%` flips `p95` discontinuously from `0.01 ms` to `~29 ms`. At `~42 FPS` (*KCD II* Async), normal `pre_dt2` is only `~42 ms`, so `20%–30%` of frames wait in every block. DX12 Overlap exhibits the exact same bimodal wait (`live_stages_ms.admission_wait p50 = 0.0015 ms`, `p95 = 39.88 ms` in `r34_a_dx12_b1.json`), except DX12 waits *before* capture (`--vk-pace-before-capture` tests moving Vulkan's wait to match).

### `1x 640+` (`Super640`, 60% Center) vs Plain `1x 640` Offline Evaluation (Real Hexagon V81 Preset B, 7 Open-Source Game Frames)

Evaluated via frozen `universal_hexagon_overlay.exe --render-batch` (`models/dlss5_presetb_unified`, `area_proxy=true`, zero proprietary captures) across all 7 frames in `assets/quality-games/` (`ad_queens`, `ad_volley`, `stk_forest`, `stk_hud`, `stk_night`, `xonotic_hud`, `xonotic_storm`), plus a 5-frame `(+2, +1) px/frame` slow pan (`temporal=0.30`):

| Resolution & Aspect | Effective Center (`60%`) | Hexagon V81 QNN / Proc (ms) `640 → 640+` | Center Edit Detail HF (`640 → 640+`) | Edge Edit Detail HF (`640 → 640+`) | Slow-Pan Flicker RMS Center / Edge (`640 → 640+`) | Direct MAE (`0..255`) Center / Edge |
|---|---|---:|---:|---:|---:|---:|
| **`16:10` `2880×1800`** | `720×450` *(reclaims 64 letterbox cols; −37.5% V / −9.7% H edge cells)* | `21.96/24.91 → 21.92/25.01` (`+0.10 ms`) | `0.599 → 0.647` (**`+8.0%`**) | `0.550 → 0.528` (`−4.0%`) | `1.464→1.450` (`−1.0%`) / `1.231→1.303` (`+5.8%`) | `1.607 / 1.709` |
| **`16:9` `2560×1440`** | `800×450` *(−37.5% edge cells per axis)* | `21.92/24.54 → 22.06/24.58` (`+0.04 ms`) | `0.677 → 0.768` (**`+13.4%`**) | `0.625 → 0.602` (`−3.7%`) | `1.650→1.495` (`−9.4%`) / `1.535→1.288` (`−16.1%`) | `1.602 / 1.713` |

*(Live in-game GPU/SoC cost for `1x 640+` vs plain `1x 640` remains to be measured on an open game window; Hexagon V81 NPU latency is unchanged because both run the exact same `640×360` graph.)*
