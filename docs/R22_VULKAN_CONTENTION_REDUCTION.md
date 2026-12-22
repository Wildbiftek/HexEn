# r22 · Vulkan contention reduction on Snapdragon X2 Elite Extreme

Source build investigation of WDDM Node-0 contention on the experimental pure Vulkan path ([async_vulkan.cpp](../native/async_vulkan.cpp)), measured on Snapdragon X2 Elite Extreme (`Qualcomm(R) Adreno(TM) X2-90 GPU`, Windows 11 ARM64 build `28000`, `120 Hz`, `AC=1`).

**DX12 Overlap remains the shipping `Auto` default.** Every new probe, flag, and schedule variant in this study is source-only with `installable=false`.

> [!IMPORTANT]
> **Lock-screen test boundary (`PresentMode=4`)**: All live-player contention runs below executed unattended while Windows remained locked (`events.modes = {"4": ...}`, DWM Composed Flip). `async_duel_report` marks every `mirrored` display comparison `"qualified": false` because Mode 4 does not qualify for Mode 8 hardware overlay scoring. Do not cite Mode 4 display ages as Mode 8 gameplay telemetry. Offscreen WDDM microbenchmarks, calibrated Vulkan GPU timestamps, capture-fence dispatch waits, WGC handoff cadence (`fresh_hz`), synthetic producer rate (`load_batches_per_s`), and SoC power rails (`SOC`, `GPU`, `NPU`, `soc_mj`) remain valid and directly comparable across arms.

---

## Summary of conclusions

| Candidate / Investigation | Verdict | Measured result on Snapdragon X2 Elite Extreme |
|---|---|---|
| `VK_EXT_host_image_copy` / `vkCopyImageToMemory` (`--vk-host-proxy`) | **Rejected** | `vkCopyImageToMemory` returns `VK_ERROR_OUT_OF_HOST_MEMORY` (`VkResult -1`) on imported D3D11 WGC-identical `2880x1800` FP16 textures (`d3d11_external_host_transfer=false`). Local `OPTIMAL` control copies take **56.62 ms p50** idle / **54.71 ms p50** contended (sparse 224-row probe **7.55 / 6.83 ms p50**), exceeding the `6.0 ms` viability gate. |
| `Dozen` `Family 1` (`vk-dozen-async`) Node-4 routing | **Diagnostic only** | Moves PDH accounting to `engtype_Compute` (`eng_4`, `2573.97 ms`), matching `dx12-compute` (`2565.21 ms`) while native Qualcomm `Family 1` bills `eng_0_engtype_3D` (`2506.38 ms`). Contended service delay worsens to **8.77 ms p50 / 15.78 ms p95** vs **3.41 / 10.21 ms** on native Vulkan and **0.086 / 0.158 ms** on `DX12 Compute`. |
| `zero-compute-host-skipsem` (`Family 1` + `--vk-skip-ready-sem`) | **Retained (source-only test)** | Under `--graphics 1`, cut calibrated `gpu.proxy_start` p50 by **92%** (`16.85 -> 1.30 ms`), lifted fresh cadence (`23.72 -> 25.31 fresh/s`), and led pure Vulkan in mirrored `--graphics 1` runs (**24.73 / 24.41 fresh/s**, `2,090.9 / 2,124.2 mJ`). |
| `zero-gfx-host-piggy` (`Family 0` + `--vk-piggyback-proxy`) | **Rejected** | Unconditionally folding `vkProxy` + `vkFlow` + `vkFragment` into one submit removed early proxy submissions (`0/356` early) and delayed NPU handoff (`19.90–19.93 ms` p50 `--graphics 1`), trailing all arms at **21.20 / 21.55 fresh/s** (`--graphics 1`) and **23.61 / 23.66 fresh/s** (`--graphics 4`). |
| `zero-gfx-host-demand` (`Family 0` + `--vk-demand-proxy`) | **Retained (source-only test)** | NPU busy/EMA lookahead stayed mostly early under `--graphics 4` (`5–7/357` folded) with **26.24 / 25.80 fresh/s** and the lowest `timed_fresh_age` p95 (**74.67 / 71.04 ms**). Under `--graphics 1`, `37–41/356` folded passes shifted phase alignment and pushed `source_to_offer` p50 from `2.34–2.55 ms` up to `17.25–17.46 ms`. |
| Game-side cap + queue depth limit (`--groups 4 --rate 45 --window 2`) | **Strongest relief** | Capping producer rate ~10–12% below saturation (`45.00` vs `~50–51 batches/s`) dropped GPU draw (`~31 W -> ~28 W`) and restored **29.63–30.05 fresh/s** across both `dx12` and pure Vulkan. Bounding in-flight depth (`--window 2`) cut `zero-compute-host` `source_to_offer` p95 from `13.81 / 13.43 ms` to `8.81 / 8.27 ms`. |

---

## 1. Offscreen probes: host image copy and Dozen Node 4 routing

Tooling: [vk_contention_lab.py](../scripts/vk_contention_lab.py), [vulkan_host_read_probe.cpp](../native/vulkan_host_read_probe.cpp), [vk_priority_audit.hpp](../native/vk_priority_audit.hpp), [preempt_producer.cpp](../tests/preempt_producer.cpp), [preempt_consumer.cpp](../tests/preempt_consumer.cpp), [soc_scope.py](../scripts/soc_scope.py).  
Local output artifact: `results/scheduling/vk_contention_1797959110507295500/vk_contention_study.json` (idle baseline in `host_read_idle.json`).

### 1.1 `VK_EXT_host_image_copy` / Vulkan 1.4 `vkCopyImageToMemory`

The standalone probe created a `2880x1800` `R16G16B16A16_FLOAT` (`41,472,000 B`) source matching WGC scRGB geometry, queried `VK_IMAGE_USAGE_HOST_TRANSFER_BIT` support, imported an external D3D11 shared handle, and also benchmarked a local `OPTIMAL` Vulkan image control paired with the project's NEON `320x192` + `384x224` downsampler:

* **Imported D3D11 texture (`d3d11_external_host_transfer = false`)**: `vkGetPhysicalDeviceImageFormatProperties2`, `vkCreateImage`, `vkAllocateMemory`, and `vkBindImageMemory` all succeeded (`VK_SUCCESS`), but `vkCopyImageToMemory` failed with `VkResult -1` (`VK_ERROR_OUT_OF_HOST_MEMORY`).
* **Local `OPTIMAL` control (`exact_parity_diffs = 0`, `max_abs_diff = 0.0`, `iters = 60`)**:
  * **Idle (`host_read_idle.json`)**: full `2880x1800` copy **56.6231 ms p50** / **58.3217 ms p95** / **63.3052 ms max**; NEON downsample **0.5723 ms p50** / **0.7412 ms p95**; total **57.2281 ms p50** / **58.9148 ms p95**. Sparse 224-row probe (`5,160,960 B`, `approximate_subregion_probe`, `sparse_parity_diffs = 0`): **7.5537 ms p50** / **11.4786 ms p95**.
  * **Contended (`dx12-gfx c=4 d=2 gfx_draw` at `57.659 batches/s`, `SOC = 44.1188 W`, `GPU = 30.8374 W`)**: full copy **54.707 ms p50** / **56.3229 ms p95**; NEON downsample **0.5896 ms p50** / **0.655 ms p95**; total **55.313 ms p50** / **56.9009 ms p95**; sparse 224-row probe **6.8288 ms p50** / **11.61 ms p95**.

**Outcome**: Software UBWC detiling in `vkCopyImageToMemory` costs ~55 ms even when completely idle (~7 ms for just an 11% row slice), far above the 6 ms gate, and cannot run directly on imported D3D11 WGC textures.

### 1.2 `Dozen` `Family 1` (`vk-dozen-async`) PDH node mapping vs native queues

Using `select_dozen_diagnostic_device` (`--allow-dozen-diagnostic`) in [vk_priority_audit.hpp](../native/vk_priority_audit.hpp), we verified both WDDM PDH engine routing (`\GPU Engine(*)\Running Time`) and 2-round mirrored contention under `dx12-gfx c=4 d=2 gfx_draw`:

| Probe | Physical adapter / queue | Observed PDH engine (`Running Time`) | Contended service delay p50 / p95 / p99 (ms) | GPU exec p50 (ms) | Producer batches/s | SoC W |
|---|---|---|---:|---:|---:|---:|
| `dx12-gfx` | Native DX12 3D | `phys_0_eng_0_engtype_3D` (`2504.05 ms`) | — | — | — | — |
| `dx12-compute` | Native DX12 Compute | `phys_0_eng_4_engtype_Compute` (`2565.21 ms`) | **0.0860 / 0.1580 / 0.2357** | `2.06–2.40` (`GetClockCalibration`) | 57.873 | 38.227 |
| `vk-async` | Native Qualcomm `Family 1` | `phys_0_eng_0_engtype_3D` (`2506.38 ms`) | **3.4118 / 10.2109 / 14.2360** | `0.0144` (`vkGetCalibratedTimestamps`) | 57.341 | 38.864 |
| `vk-dozen-async` | Microsoft Dozen (`D3D12`) `Family 1` | `phys_0_eng_4_engtype_Compute` (`2573.97 ms`) | **8.7729 / 15.7803 / 16.7883** | `4.13` (`fence_wait_upper_bound`) | 57.798 | 37.821 |

**Outcome**: `Dozen` routes `Family 1` onto WDDM Node 4 (`engtype_Compute`), confirming that WDDM node choice is a translation/ICD property rather than hardware capability. However, Dozen's translation overhead yields **2.6x** worse median service delay than native Qualcomm Vulkan and over **100x** worse than native DX12 Compute, so `vk-dozen-async` stays strictly diagnostic.

---

## 2. Pure Vulkan reducer implementations and numerical parity

Implemented across [async_vulkan.hpp](../native/async_vulkan.hpp), [async_vulkan.cpp](../native/async_vulkan.cpp), [live_hybrid.hpp](../native/live_hybrid.hpp), [universal_hexagon_overlay.cpp](../native/universal_hexagon_overlay.cpp), [async_schedules.py](../scripts/async_schedules.py), and [async_duel_report.py](../scripts/async_duel_report.py), with schedule/validation unit tests in [test_vk_contention.py](../tests/test_vk_contention.py):

1. **`--vk-skip-ready-sem` (`zero-compute-host-skipsem`, `zero-gfx-host-skipsem`)**: skips waiting on the external WGC capture-ready semaphore when the capture fence is already signaled or ordered ahead of submission.
2. **`--vk-piggyback-proxy` (`zero-gfx-host-piggy`)**: on single-queue `Family 0` (`--vk-ring 1`), records `vkProxy`, a full `cpuAndGpu` memory barrier, `vkFlow`, and `vkFragment` into one command buffer and one `vkQueueSubmit`, eliminating separate proxy queue submissions (`proxy_early = 0`, `proxy_piggybacked = all frames`).
3. **`--vk-demand-proxy` (`zero-gfx-host-demand`)**: connects lock-free atomic NPU busy/unread/EMA-duration state in `universal_hexagon_overlay.cpp` to `AsyncVk::proxyNeeded` (`ema - 4.0 ms` lookahead) so `Family 0` issues early proxy submissions while Hexagon is ready or nearing completion, and folds proxy work onto `draw` only while Hexagon is mid-pass.

In combined dynamic resize + pixel parity verification (`results/async-vulkan/1797959394934820300`, `--once --verify --resize --seconds 14`):

| Mode | Frames | `early / piggy / sem_skipped` | Proxy component checks (diff = 0) | Final swapchain checks (max diff `<= 0.0009765625`) |
|---|---:|---|---:|---:|
| `0-zero-gfx-host` | 1,575 | `1575 / 0 / 0` | 1,545 (`683,458,560`, 0 diff) | 51 (`12,129,056`, 0 fail) |
| `0-zero-gfx-host-skipsem` | 1,586 | `1586 / 0 / 1` | 1,555 (`687,882,240`, 0 diff) | 52 (`12,399,256`, 0 fail) |
| `0-zero-gfx-host-piggy` | 1,572 | `0 / 1572 / 35` | 1,408 (`622,854,144`, 0 diff) | 51 (`12,129,056`, 0 fail) |
| `0-zero-gfx-host-demand` | 1,579 | `7 / 1572 / 91` | 1,451 (`641,875,968`, 0 diff) | 51 (`12,129,056`, 0 fail) |

---

## 3. Calibrated GPU timestamps and mirrored contention benchmarks

All runs in this section captured `30 Hz` (`--source-interval 4`) `2880x1800` HDR WGC input on locked desktop (`PresentMode=4`) with `--load 3`.

### 3.1 Calibrated `-time` markers under `--graphics 1` contention

Artifact: `results/async-vulkan/1797959527690372300/summary.json` (12 s per arm, synthetic producer ~`52.04–52.30 batches/s`, `fence.ready = 211–212 / 211–212`).

| Mode (`-time`) | Fresh/s | `source_to_offer` p50 / p95 (ms) | `gpu.proxy_start` p50 / p95 (ms) | `fence.ready_by` p50 (ms) | `fresh_age` p50 / p95 (ms) | `early / piggy / sem` | SoC W | `soc_mj` (timed_mj) |
|---|---:|---:|---:|---:|---:|---|---:|---:|
| `zero-compute-host-skipsem-time` | **25.31** | **1.91 / 21.53** | **1.30 / 19.43** | 0.0589 | 39.45 / 56.03 | `355 / 0 / 355` | 52.79 | **2085.2** (2085.2) |
| `zero-compute-host-time` | 23.72 | 17.55 / 20.60 | 16.85 / 18.75 | 0.0628 | 38.94 / 56.67 | `355 / 0 / 0` | 51.74 | 2181.0 (2220.6) |
| `zero-gfx-host-skipsem-time` | 23.69 | 2.60 / 20.22 | 16.65 / 19.20 | 0.0565 | 39.35 / 57.84 | `356 / 0 / 356` | 51.72 | 2183.5 (2183.5) |
| `zero-gfx-host-demand-time` | 22.81 | 17.40 / 35.80 | 16.80 / 34.95 | 0.0632 | 39.47 / 59.98 | `315 / 41 / 356` | 50.62 | 2218.6 (2218.6) |
| `zero-gfx-host-piggy-time` | 21.19 | 19.92 / 36.95 | 17.55 / 34.76 | 0.3859 | 39.80 / 61.22 | `0 / 356 / 356` | 51.52 | 2431.2 (2447.5) |

Skipping the external ready semaphore on `Family 1` (`zero-compute-host-skipsem-time`) cut calibrated `gpu.proxy_start` p50 from `16.85 ms` down to `1.30 ms` while proxy GPU execution span stayed constant (`0.4724–0.4759 ms` p50 across all five arms). On `Family 0` (`zero-gfx-host-*`), `proxy_start` remained at `16.65–17.55 ms` because `Family 0` queues behind HexEn's own swapchain draw/present submissions (`lanes = [356, 0, 0]`).

### 3.2 Two-round mirrored duels (`--graphics 1` vs `--graphics 4`)

**Light contention (`--graphics 1`)**: `results/async-vulkan/1797959745994795400/summary.json` (~`52.10–52.74 batches/s`, 2 rounds per mode).

| Mode (Round 0 / Round 1) | Fresh/s | `source_to_offer` p50 / p95 (ms) | `fresh_age` p95 (ms) | `timed_fresh_age` p95 (ms) | `early / piggy` | SoC W | `soc_mj` |
|---|---:|---:|---:|---:|---|---:|---:|
| `zero-compute-host-skipsem` | **24.73 / 24.41** | **2.41/35.95** / **2.34/20.58** | 57.47 / 56.92 | **104.31 / 104.24** | `356/0`, `355/0` | 51.72 / 51.86 | **2090.9 / 2124.2** |
| `zero-compute-host` | 24.04 / 24.97 | 2.65/36.02 / 2.15/35.85 | 58.66 / 56.72 | 116.53 / 104.45 | `356/0`, `356/0` | 52.35 / 51.34 | 2177.3 / 2056.1 |
| `zero-gfx-host-skipsem` | 24.41 / 24.02 | 2.55/35.98 / 2.34/35.82 | 58.42 / 58.40 | 104.63 / 105.68 | `355/0`, `356/0` | 51.61 / 51.72 | 2114.6 / 2152.6 |
| `zero-gfx-host-demand` | 23.18 / 23.74 | 17.46/35.97 / 17.25/35.60 | 57.66 / 58.01 | 103.70 / 104.15 | `319/37`, `314/41` | 50.91 / 50.95 | 2196.4 / 2145.8 |
| `zero-dx12-uma-host-wake` | 22.63 / 23.48 | 17.31/33.46 / 17.35/18.16 | 56.16 / 41.70 | 103.96 / 105.83 | `0/0`, `0/0` | 51.01 / 50.83 | 2254.2 / 2165.2 |
| `dx12` (`103` & `176` timed) | 22.61 / 23.14 | 18.19/35.23 / 18.14/36.36 | 59.81 / 60.11 | 105.88 / 105.93 | — | 49.80 / 50.57 | 2202.2 / 2185.1 |
| `zero-gfx-host-piggy` | 21.20 / 21.55 | 19.90/37.28 / 19.93/37.28 | 61.00 / 61.19 | 104.31 / 117.66 | `0/356`, `0/355` | 51.31 / 51.14 | 2419.9 / 2373.5 |

**Heavier contention (`--graphics 4`)**: `results/async-vulkan/1797960022726967100/summary.json` (~`49.47–51.38 batches/s`, 2 rounds per mode).

| Mode (Round 0 / Round 1) | Fresh/s | `source_to_offer` p50 / p95 (ms) | `fresh_age` p95 (ms) | `timed_fresh_age` p95 (ms) | `early / piggy` | SoC W | `soc_mj` |
|---|---:|---:|---:|---:|---|---:|---:|
| `zero-dx12-uma-host-wake` | **27.27 / 27.72** | 8.89/13.55 / 9.17/13.49 | 37.60 / 37.82 | 78.38 / 80.08 | `0/0`, `0/0` | 50.65 / 50.61 | **1857.3 / 1825.7** |
| `zero-compute-host` | 26.01 / 26.42 | 9.04/13.68 / 9.02/13.35 | **37.22 / 37.82** | 77.97 / 79.35 | `356/0`, `357/0` | 51.51 / 50.22 | 1980.6 / 1901.2 |
| `zero-gfx-host-demand` | 26.24 / 25.80 | 9.01/13.41 / 8.96/14.21 | 37.36 / 37.37 | **74.67 / 71.04** | `352/5`, `350/7` | **49.80 / 50.26** | 1897.7 / 1948.2 |
| `dx12` (`152` & `157` timed) | 23.87 / 25.52 | 9.09/21.39 / 8.72/21.37 | 65.78 / 67.45 | 92.42 / 103.01 | — | 50.39 / 50.59 | 2110.9 / 1982.3 |
| `zero-gfx-host-piggy` | 23.61 / 23.66 | 10.20/18.17 / 10.17/14.48 | 65.48 / 37.15 | 86.17 / 75.45 | `0/357`, `0/356` | 51.45 / 50.08 | 2178.7 / 2117.0 |

Note that `zero-gfx-host-demand` barely folded (`1.4–2.0%`) under `--graphics 4`, acting nearly identically to early submission while holding `timed_fresh_age` p95 lower than both `zero-compute-host` and `dx12`. Under `--graphics 1`, folding ~11% (`37–41` frames) knocked the NPU offer phase into the ~17 ms late bucket (`17.46 / 17.25 ms`).

---

## 4. Producer-side Node-0 saturation relief (`--rate 45 --window 2`)

Artifact: `results/async-vulkan/1797960235834609000/summary.json` (`--groups 4 --window 2 --rate 45 --compare-unbounded --source-interval 4 --seconds 12`). Every run hit `load_batches_per_s = 45.00` cleanly.

| Mode (`g4-w0` vs `g4-w2`, Round 0 / Round 1) | Fresh/s | `source_to_offer` p50 / p95 (ms) | `fresh_age` p95 (ms) | `timed_fresh_age` p95 (ms) | SoC W (GPU W) | `soc_mj` |
|---|---:|---:|---:|---:|---:|---:|
| `dx12-g4-w0` | 29.95 / 30.00 | 5.71/8.40 / 5.20/7.44 | 35.80 / 35.54 | 63.76 / 63.70 | 45.83 (27.24) / 49.28 (28.08) | 1530.2 / 1642.5 |
| `dx12-g4-w2` | **30.00 / 30.02** | 6.14/9.23 / 5.46/7.27 | **35.29 / 35.32** | **54.68 / 61.61** | 47.33 (27.80) / 47.31 (28.03) | 1577.5 / 1575.7 |
| `zero-compute-host-g4-w0` | 29.68 / 26.45 | 5.44/13.81 / 7.73/13.43 | 35.47 / 35.59 | 63.93 / 63.87 | 48.45 (28.18) / 47.64 (28.28) | 1632.4 / 1801.6 |
| `zero-compute-host-g4-w2` | **30.00 / 29.95** | 7.29/8.81 / 5.63/8.27 | 36.13 / 35.95 | 63.95 / 63.88 | 47.75 (28.22) / 47.31 (27.92) | 1591.8 / 1580.0 |
| `zero-gfx-host-demand-g4-w0` | 29.63 / 29.72 | 8.08/12.84 / 8.04/12.89 | 35.78 / 35.51 | 63.88 / 63.66 | 48.19 (28.44) / 46.98 (27.79) | 1626.4 / 1580.7 |
| `zero-gfx-host-demand-g4-w2` | **29.65 / 30.05** | 4.14/11.31 / 6.21/10.45 | 35.39 / 35.31 | 62.53 / 63.07 | 47.07 (27.74) / 47.52 (27.92) | 1587.4 / 1581.3 |

1. **Moderate GPU headroom (`45` vs `~50–51 batches/s`) solves Node-0 contention on both APIs**: reducing producer submission rate by ~10–12% trimmed GPU rail draw by ~`2.5–3.2 W`, raised fresh NPU corrections from `23.9–26.4 Hz` up to full **29.6–30.05 Hz**, and cut SoC energy per update from `1,900–2,110 mJ` down to `~1,580 mJ`.
2. **Swapchain queue-depth bound (`--window 2`) prevents bursty stalls**: at identical `45.00 batches/s`, `zero-compute-host-g4-w0` still dipped to `26.45 fresh/s` in Round 1 (`source_to_offer` p95 `13.43 ms`, worker observer p95 `16.97 ms`), whereas `--window 2` tightened `source_to_offer` p95 to `8.27–8.81 ms` (`obs p95` `8.17–8.70 ms`) and held **29.95–30.00 fresh/s** across both rounds.

---

## 5. Reproduce

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.vk_contention_lab
& $py -B -m scripts.async_vulkan --prime
& $py -B -m scripts.run_universal_overlay --build-only
& $py -B -m scripts.async_duel --once --verify --resize --seconds 14 --modes zero-gfx-host zero-gfx-host-skipsem zero-gfx-host-piggy zero-gfx-host-demand
& $py -B -m scripts.async_duel --once --graphics 1 --source-interval 4 --seconds 12 --modes zero-compute-host-time zero-compute-host-skipsem-time zero-gfx-host-skipsem-time zero-gfx-host-piggy-time zero-gfx-host-demand-time
& $py -B -m scripts.async_duel --graphics 1 --source-interval 4 --seconds 12 --modes dx12 zero-compute-host zero-compute-host-skipsem zero-gfx-host-skipsem zero-gfx-host-piggy zero-gfx-host-demand zero-dx12-uma-host-wake
& $py -B -m scripts.async_duel --graphics 4 --source-interval 4 --seconds 12 --modes dx12 zero-compute-host zero-gfx-host-piggy zero-gfx-host-demand zero-dx12-uma-host-wake
& $py -B -m scripts.async_duel --groups 4 --window 2 --rate 45 --compare-unbounded --source-interval 4 --seconds 12 --modes dx12 zero-compute-host zero-gfx-host-demand
```

Re-test on an **unlocked HDR desktop (`PresentMode=8`)** and live foreground gameplay (`--pid <game-pid>`) before considering any change to the `DX12 Overlap` default.
