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

*(Note: in Async `auto`/`on`, `present_wait_p95` jumped from `0.003 ms` in `off` to `28.29–30.07 ms` across blocks 2–6 while Sync remained `0.007 ms`; r34 Step 1a adds per-frame `dx12_wait_ms` vs `present_wait_ms` vs `acquire_ms` logging and gap correlation to separate CPU DX12 wait stalls from depth-2 FIFO pacing.)*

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

## 3. Offscreen Parity Self-Checks (Final `d1f20b6` Binary)

- **Unit test suite:** `760/760` passed (`17` skipped), `verify_project_health`: **ALL PASS**.
- `--verify-sync-selfcheck` (DX12 HDR Matched Sync): **PASS** (`worst_rms = 0.000406`, `worst_max = 0.005859`).
- `--verify-sync-sdr` (DX12 SDR Matched Sync): **PASS** (`worst_rms = 0.000240`, `worst_max = 0.003922`).
- `--verify-vk-selfcheck` (Vulkan 1.4 Apex + ION Coherency): **PASS** (`hdr/sdr/degraded_max_err = 0.0`, `ion_coherency.verified_mismatches = 0`).
- `--verify-vk-sync` (Vulkan 1.4 Matched Sync HDR, SDR & Foveated `512→448`): **PASS** (`hdr rms=0.000347`, `sdr rms=0.000213`, `foveated rms=0.000338`, `1` FP16 ULP / `1/255` LSB).
