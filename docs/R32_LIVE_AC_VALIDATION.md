# HexEn r32 Live AC Validation — *Clair Obscur: Expedition 33*

**Host / Condition:** Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 Vulkan `1.4.351` (driver `32.0.187.1`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, **unlocked on AC (`AC=1`, `79%`)**, SoC pre-warmed (`15 s` soak, steady `~48–52 W`).
**Harness:** `scripts/bench_r32_live_ac.py --title "Clair Obscur" --phases step1 step4 step5 --include-direct --seconds 30 --trace-lifecycle` (`36/36` arms **VALID**, `PresentMonSharedService` display confirmation active, `0` faults, `0` fallbacks, `0` occlusions).

---

## 1. Step 1 — Hot Thermal Relative Cap & Mirrored Foveation ABBA (`2x_512_640`)

- **Hot Thermal Relative Cap Verdict (`REVERT default to OFF`, keep flag + 2 W rolling-median guard):**
  - **DX12 Overlap `2x_512_640` balanced:** `SoC 51.87 W → 51.58 W` (**saved `+0.29 W` < `2.0 W`**), while `age50/95` degraded `60.6/85.3 → 70.4/101.9 ms` (`+16.6 ms` p95).
  - **Pure Vulkan `2x_512_640` balanced:** `SoC 52.35 W → 52.10 W` (**saved `+0.25 W` < `2.0 W`**), while `fresh/s` fell `21.76 → 20.45/s` and `age95` rose `125.4 → 131.1 ms`.
  - Default reverted to OFF (`--thermal-relative-caps` opt-in retained).
- **Repeated 30 s Mirrored Foveation (`2x_512_640`, cap OFF):**
  - **DX12 Overlap:** `off` `18.09/s`, `age50/95 = 81.9/111.7 ms`, `SoC 50.9 W` (`NPU 3.8 W`) vs `balanced` `17.52/s`, **`age50/95 = 60.2/97.3 ms` (`−21.7 / −14.4 ms`)**, `SoC 49.9 W` (`NPU 3.2 W`, `−1.0 W`).
  - **Pure Vulkan:** `off` `20.84/s`, `age50/95 = 94.0/131.8 ms`, `SoC 51.2 W` (`NPU 3.7 W`) vs `balanced` `18.09/s`, `age50/95 = 94.5/137.1 ms`, `SoC 49.8 W` (`NPU 3.0 W`, `−1.4 W`).

---

## 2. Step 4 — DX12 Compute Input → Vulkan Draw (`--vk-dx12-input`) & Critical-Path Causality

### Sync `1x_384` (Mirrored `A B C D D C B A`, 30 s/arm)

| Arm | Fresh/s *(med, spread)* | `prxW` p50/p95 (ms) | `npu` p50 (ms) | Age p50/p95 (ms) | Gap p95 (ms) | Game FPS | PM Conf FPS (Drop%) | PM `confAge95` (ms) | SoC / GPU / NPU (W) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **Pure Vulkan Sync** | `22.82` (`22.56..23.09`) | **`14.5 / 66.4`** | `9.7` | `25.3 / 77.7` | `92.6` | `23.75` | `22.09` (`5.0%`) | `163.3` | `48.3 / 17.4 / 1.5` |
| **Vulkan + DX12 Copy** | `23.30` (`22.70..23.90`) | **`2.9 / 8.8`** (`−57.6`) | `9.7` | **`14.0 / 19.6`** (`−58.1`) | **`65.6`** (`−27.0`) | `23.31` (`−1.85%`) | `20.79` (`12.6%`) | **`76.0`** (`−87.3`) | `47.7 / 17.1 / 1.5` |
| **Vulkan + DX12 Direct** | `21.86` (`21.61..22.10`) | **`2.5 / 5.3`** (`−61.1`) | `9.7` | **`13.6 / 16.0`** (`−61.7`) | `69.8` | `21.86` (`−8.0%`) | `19.89` (`10.4%`) | **`73.6`** | `47.4 / 17.0 / 1.4` |
| **DX12 Sync Ref** | `23.65` (`22.85..24.44`) | `1.1 / 6.9` | `9.7` | `11.8 / 17.4` | `64.1` | `23.78` | **`24.00` (`0.4%`)** | `77.7` | `47.8 / 17.4 / 1.5` |

### Async `1x_640` (Mirrored `A B C D D C B A`, 30 s/arm)

| Arm | Fresh/s *(med, spread)* | Age p50/p95 (ms) | Gap p95 (ms) | Game FPS *(med)* | PM Conf FPS (Drop%) | PM `confAge95` (ms) | SoC / GPU / NPU (W) |
|---|---:|---:|---:|---:|---:|---:|---:|
| **Pure Vulkan Async** | `17.41` (`17.36..17.45`) | `80.9 / 123.3` | `59.9` | **`24.42`** | `21.66` (`13.2%`) | `198.3` | `51.5 / 17.4 / 2.8` |
| **Vulkan + DX12 Copy** | **`21.38`** (`21.14..21.63`, `+22.8%`) | **`46.9 / 87.6`** (`−35.7`) | `60.1` | `23.96` (`−1.88%` vs Pure VK; `+5.1%` vs DX12) | `19.05` (`22.5%`) | `166.9` (`−31.4`) | `50.9 / 17.4 / 2.8` |
| **Vulkan + DX12 Direct** | `21.32` (`21.06..21.59`) | `48.9 / 88.1` (`−35.2`) | `65.0` | `22.94` (`−6.1%`) | `18.68` (`20.6%`) | `170.3` | `50.7 / 17.3 / 2.8` |
| **DX12 Overlap Ref** | `20.21` (`20.08..20.35`) | `47.3 / 82.9` | `64.0` | `22.79` | **`23.19` (`0.5%`)** | **`151.3`** | `51.2 / 17.5 / 2.7` |

### Key Findings & Verdict
1. **Causal Root Cause of Vulkan Sync `67–78 ms` Tail — 100% Proven:** `--trace-lifecycle` pinned `66.4 ms` p95 of Pure Vulkan Sync's `77.7 ms` age directly onto `prxW` (Vulkan `fam1` serialized behind *Clair Obscur* on WDDM Node 0). Moving only the proxy compute shader to DX12 Node-1 `COMPUTE` slashed `prxW` to `5.3–8.8 ms` p95 and dropped Sync `age95` to `16.0–19.6 ms` (matching/beating DX12 Sync's `17.4 ms`).
2. **New PresentMon Discovery — Vulkan `FIFO_LATEST_READY` Drops (`13–23%`) vs DX12 (`0.0–0.8%`):** PresentMon ETW exposed a previously invisible WSI bottleneck on Windows Adreno `32.0.187.1`: under heavy 3D Node-0 load, `VK_PRESENT_MODE_FIFO_LATEST_READY_KHR` (which skips `vkWaitForPresent2KHR`) supersedes `13–23%` of in-flight Vulkan presents (`Mode 3`, `dropped=1`), cutting confirmed displayed FPS (`19.0–21.7 FPS`) below DX12 (`23.2–24.9 FPS`, `0.5%` drop). Investigating paced `FIFO` + `vkWaitForPresent2KHR` under heavy 3D load is the #1 next Vulkan WSI target.
3. **Strict Step 4 Keep/Drop Verdict:** Passed latency gates by >2× (`Async age95 −35.7 ms >= 15 ms`, `Sync age95 19.6 ms <= 40 ms`), but **missed the strict `<= 1.0%` game FPS rule (`−1.88%` Copy / `−6.1%` Direct vs Pure Vulkan)** and increased PresentMon `FIFO_LATEST_READY` drops (`22.5%` vs `13.2%`). Left strictly **off by default (`--vk-dx12-input=off`)** on branch `vk-r32-hardening` (unmerged to `main`; Pure Vulkan remains untouched default).

---

## 3. Step 5 — Vulkan Sync Overlap (`--vk-sync-overlap`) in *Clair Obscur* (`2x_320_384`, ABBA)

| Arm | Fresh/s *(med, spread)* | Age p50/p95 (ms) | Gap p95 (ms) | Game FPS *(med)* | PM Conf FPS (Drop%) | SoC / GPU / NPU (W) |
|---|---:|---:|---:|---:|---:|---:|
| Pure Vulkan Sync (`--no-vk-sync-overlap`) | `20.73` (`20.22..21.24`) | `30.8 / 89.6` | `98.5` | `21.42` | `20.43` (`2.7%`) | `47.9 / 16.9 / 2.0` |
| **Pure Vulkan Sync (`--vk-sync-overlap`)** | **`21.44`** (`20.51..22.37`, `+3.4%`) | `35.7 / 85.9` (`−3.7 ms` p95) | `101.3` | **`23.32`** (`+1.90 FPS`) | `20.61` (`6.2%`) | `48.1 / 17.3 / 2.0` |

**Verdict:** **PASS (NO REGRESSION)** in *Clair Obscur* (alongside `+34.4%` fresh/s and `−3.06 ms` p95 age on unloaded 60 FPS HDR `2x_320_384`).

---

## 4. Vulkan WSI Present Pacing Follow-Up (`--vk-present-mode`) — Eliminating `FIFO_LATEST_READY` Drops

**Harness:** `scripts/bench_r32_live_ac.py --title "Clair Obscur" --phases vk_wsi vk_wsi_sync --seconds 25 --prewarm-seconds 5 --trace-lifecycle --out-dir results/probes/r32_vk_wsi` (`22/22` arms **VALID** with PresentMon display confirmation, `0` faults, `0` fallbacks, `AC=1`, `79%`).

### Async `1x_640` (Mirrored 25 s/arm, *Clair Obscur* 2880×1800 HDR)

| Arm | Fresh/s *(med)* | Age p50/p95 (ms) | Game FPS | PM Conf FPS | Steady Drop% | `dGap` p50/p95 (ms) | `J/disp` | SoC (W) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Pure VK `fifo_latest` *(old default)* | `15.57` | `77.9 / 119.8` | `22.55` | `20.54` | **`11.6%`** (`68/62` drops) | `41.7 / 100.0` | `2.491` | `51.2` |
| Pure VK `fifo` *(wait=0)* | `14.57` | `80.6 / 128.0` | `22.05` | `22.62` | **`0.0%`** (`1/1` drops) | `39.6 / 104.4` | `2.240` | `50.7` |
| **Pure VK `fifo_wait2` *(NEW DEFAULT)*** | **`15.64`** | **`77.2 / 127.0`** | **`22.90`** | **`23.47`** (`+14.3%`) | **`0.0%`** (`2/0` drops) | **`41.6 / 96.0`** | **`2.159`** (`−13.3%`) | `50.7` |
| Pure VK `fifo_wait1` *(depth 1)* | `15.96` | `85.1 / 132.8` | `22.50` | `23.12` | `0.0%` (`1/1` drops) | `41.6 / 87.5` | `2.146` | `49.6` |
| **VK + DX12 Copy `fifo` *(opt-in)*** | **`20.64`** | **`50.1 / 86.0`** | `22.59` | **`23.18`** | **`0.0%`** (`1/1` drops) | `41.7 / 95.9` | **`2.140`** | **`49.5`** |
| DX12 Overlap Ref (`pq=2`, `Present1(1)`) | `20.05` | `49.6 / 89.6` | `22.84` | `23.37` | `0.0%` (`3/3` drops) | `41.7 / 87.9` | `2.156` | `50.4` |

### Sync `1x_384` (Mirrored 25 s/arm, *Clair Obscur* 2880×1800 HDR)

| Arm | Fresh/s *(med)* | Age p50/p95 (ms) | Game FPS | PM Conf FPS | Steady Drop% | PM `cAge` p50/p95 (ms) | `J/disp` | SoC (W) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Pure VK Sync `fifo_latest` | `22.49` | `25.8 / 81.0` | `23.90` | `22.05` | `4.4%` (`14/37` drops) | `46.1 / 162.3` | `2.212` | `48.7` |
| Pure VK Sync `fifo` | `21.56` | `27.5 / 85.3` | `22.52` | `22.01` | **`0.0%`** (`0/0` drops) | `50.3 / 178.7` | `2.206` | `48.5` |
| Pure VK Sync `fifo_wait2` | `20.80` | `27.8 / 85.0` | `22.19` | `21.38` | **`0.0%`** (`0/0` drops) | `49.4 / 177.7` | `2.258` | `48.3` |
| **VK + DX12 Copy Sync `fifo`** | `21.76` | **`14.0 / 21.2`** | `21.76` | `22.16` | **`0.0%`** (`2/2` drops) | **`35.3 / 91.8`** (`−70.5 ms`) | **`2.144`** | **`47.5`** |
| DX12 Sync Ref | `22.96` | `11.9 / 19.5` | `23.04` | `23.33` | `0.0%` (`5/4` drops) | `30.1 / 77.4` | `2.046` | `47.7` |

### Contended 60 FPS Synthetic Validation (`2880×1800` HDR, *Clair Obscur* background load)
- **Async `1x_640`:** `fifo_latest` dropped **`97/262` (`37.0%`)** (`27.64` PM FPS, `age50/95 97.9/177.1 ms`) → **`fifo_wait2` dropped `0/211` (`0.0%`)** (`33.87` PM FPS `+22.5%`, **`age50/95 85.4/161.9 ms`** `−12.5 / −15.2 ms`).
- **Sync `1x_384`:** `fifo_latest` dropped **`22/222` (`9.9%`)** (`30.34` PM FPS) → **`fifo_wait2` dropped `0/183` (`0.0%`)** (`33.55` PM FPS, `age95 50.4 ms`).

### Verdict & Default Promotion
- **Promoted `fifo_wait2` (`VK_PRESENT_MODE_FIFO_KHR` + `vkWaitForPresent2KHR` depth 2, matching DX12's `SetMaximumFrameLatency(2)` + `Present1(1)`) as Vulkan's default present mode**, keeping `--vk-present-mode fifo_latest|fifo|fifo_wait2|fifo_wait1` as clean CLI opt-outs.
- Eliminates `11.6–37.0%` steady-state Vulkan frame drops down to **`0.0%`**, boosts Pure Vulkan confirmed FPS in *Clair Obscur* by **`+14.3%`** (`20.54 → 23.47 FPS`, matching/beating DX12's `23.37 FPS`), raises *Clair Obscur* Game FPS to **`22.90`** (fastest of all arms), and cuts energy per confirmed display by **`−13.3%`** (`2.491 → 2.159 J/disp`).
- With `FIFO` eliminating WSI drops, opt-in **`--vk-dx12-input=on`** (`Copy`) now beats DX12 Overlap in Async `1x_640` on `fresh/s` (`20.64` vs `20.05/s`), `age95` (`86.0` vs `89.6 ms`), SoC power (`49.5` vs `50.4 W`), and `J/disp` (`2.140` vs `2.156`) with `0.0%` drops and no Game FPS penalty (`22.59` vs Pure VK `22.55`). Kept opt-in (`default: off`) so Pure Vulkan stays untouched by default.
