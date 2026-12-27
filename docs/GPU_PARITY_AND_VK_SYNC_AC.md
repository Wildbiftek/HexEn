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

> **Scope & Benchmark Status Note:**
> - **Async foveation applies only to `2×` mixed presets** (pass 1 foveated, pass 2 uniform so Async motion alignment and scene rejection keep a uniform output grid). The default **`1x_640`** Async preset gets nothing from foveation; `1×` foveation is Sync-only (`1x_512 → 1x_448` in Section 1 above).
> - The `2x_512_640` rows below were captured before `--thermal-relative-caps` became default in r31 (`97fdb5a`), lasted `12 s` per arm, and ran uniform-first. A mirrored `30 s`/arm ABBA repeat on AC (with `--thermal-relative-caps` ON vs OFF, plus `1x_640` on a 60 FPS Hot game) is queued to replace these numbers and verify real Hot-band SoC watt savings.

| Arm (*Clair Obscur* Async HDR) | Renderer | Grid (Selected → Working) | Disp / Game FPS | Fresh/s | Age p50 / p95 (ms) | Gap p95 (ms) | QNN (ms) | GPU / NPU / SoC (W) | GPU Frames (`dx11=0`) |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| DX12 Async `2x_512_640` Uniform | DX12 Overlap | `2x_512_640` | `26.3 / 26.5` | `21.5` | `86.4 / 115.3` | `52.1` | `36.0` | `19.51 / 3.99 / 53.28` | `dx12=371` |
| **DX12 Async `2x_512_640` Foveated** | DX12 Overlap | `2x_512_640 → 2x_384_640` | `26.6 / 27.0` | **`23.8`** (`+10.7%`) | **`74.3 / 89.9`** (`−25.4 ms` p95) | **`50.5`** | **`30.9`** (`−5.1 ms`) | `19.97 / 4.06 / 53.48` | `dx12=375` |
| Vulkan Async `2x_512_640` Uniform | Vulkan 1.4 Apex | `2x_512_640` | `23.6 / 23.6` | `17.7` | `114.2 / 189.6` | `72.3` | `36.1` | `19.92 / 3.65 / 51.86` | `vk=333` |
| **Vulkan Async `2x_512_640` Foveated** | Vulkan 1.4 Apex | `2x_512_640 → 2x_384_640` | **`24.6 / 24.6`** | **`21.8`** (**`+23.2%`**) | **`84.7 / 148.5`** (**`−41.1 ms`** p95) | **`67.8`** | **`31.0`** (`−5.1 ms`) | `19.58 / 3.46 / 51.01` (`−0.85 W`) | `vk=349` |
| **Vulkan GPU Neural X-Ray (`heatmap`)** | Vulkan 1.4 Apex | `1x_640` | `25.7 / 25.8` | `20.6` | `80.0 / 173.3` | `58.4` | `22.0` | `19.46 / 2.61 / 49.49` | `vk=366` |
| **DX12 GPU Neural X-Ray (`delta`)** | DX12 Overlap | `1x_640` | `27.9 / 28.3` | `21.8` | `54.2 / 78.5` | `53.1` | `21.8` | `18.96 / 3.06 / 50.02` | `dx12=393` |
| **Vulkan Cinematic Look + Auto Quality** | Vulkan 1.4 Apex | `1x_640 → 1x_512` (auto) | `24.6 / 24.6` | `15.3` | `71.7 / 138.3` | `66.6` | `14.5` | `19.57 / 1.89 / 49.17` | `vk=348` |

*(Confirmed `p3_vk_cinematic_auto` applied exact `wilsjo2` Cinematic values: `nr_tone = 0.80`, `nr_structure = 0.50`, `image = {lighting: 108, color: 100, detail: 100, highlights: 25}`, and `GpuPresetHysteresis` held `1x_512` stably on Vulkan with `0` oscillation or CPU fallbacks.)*

---

## 3. Offscreen Parity Self-Checks (Final `d1f20b6` Binary)

- **Unit test suite:** `760/760` passed (`17` skipped), `verify_project_health`: **ALL PASS**.
- `--verify-sync-selfcheck` (DX12 HDR Matched Sync): **PASS** (`worst_rms = 0.000406`, `worst_max = 0.005859`).
- `--verify-sync-sdr` (DX12 SDR Matched Sync): **PASS** (`worst_rms = 0.000240`, `worst_max = 0.003922`).
- `--verify-vk-selfcheck` (Vulkan 1.4 Apex + ION Coherency): **PASS** (`hdr/sdr/degraded_max_err = 0.0`, `ion_coherency.verified_mismatches = 0`).
- `--verify-vk-sync` (Vulkan 1.4 Matched Sync HDR, SDR & Foveated `512→448`): **PASS** (`hdr rms=0.000347`, `sdr rms=0.000213`, `foveated rms=0.000338`, `1` FP16 ULP / `1/255` LSB).
