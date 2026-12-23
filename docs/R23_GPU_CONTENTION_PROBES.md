# r23 · GPU Contention Probes, Inbox Dynamic Priority, In-Frame D3D12 Fixture & DiscardResource

Hardware evaluation on Snapdragon X2 Elite Extreme (`X2E94100`, `Qualcomm(R) Adreno(TM) X2-90 GPU`, Windows 11 ARM64 build `28000.3614`, `2880x1800` `120 Hz`, AC power). All new flags and fixtures are opt-in lab tools (`installable = false`); **DX12 Overlap remains the shipping `Auto` default**.

---

## Summary Table

| Step | Result | Go / No-Go | Evidence Path |
| :--- | :--- | :--- | :--- |
| **1a. HAGS & `QUEUE_GROUPINGS` capability probe** | `HwSchMode = 2` (`enabled`); `D3D12_FEATURE_HARDWARE_SCHEDULING_QUEUE_GROUPINGS` (`60`) returned `0x00000000` (`S_OK`) with **`ComputeQueuesPer3DQueue = 0`** (compute queues not grouped with 3D). | **Complete** (instrumentation ready) | [d3d12_dyn_priority.hpp](../native/d3d12_dyn_priority.hpp), [video_caps_probe.json](../results/graphics/1797965695808635300/video_caps_probe.json) |
| **1b. `pace_game.py` `off` vs `blit` vs `overlap` prep** | Wired `wall_window_epoch_ms` + `window_power` energy sampling onto `"off"` and logged `HwSchMode` in `renderer_run.json`; live foreground game capture awaits unlocked desktop. | **Ready for live run** | [pace_game.py](../scripts/pace_game.py) |
| **2. Dynamic DX12 Global Priority (`ID3D12CommandQueue1::SetGlobalPriority`)** | `ID3D12Device9` (`0x00000000`), `CreateCommandQueue1(Flags=0)` (`0x00000000`), but `ALLOW_DYNAMIC_PRIORITY` (`0x2`) returned **`0x80070057` (`E_INVALIDARG`)** on both `DIRECT` & `COMPUTE`, and `QueryInterface(ID3D12CommandQueue1)` returned **`0x80004002` (`E_NOINTERFACE`)** on inbox `d3d12.dll` / `D3D12Core.dll` `10.0.28000.3614`. | **No-Go (Stopped cleanly)** | [d3d12_dyn_priority.hpp](../native/d3d12_dyn_priority.hpp), [video_caps_probe.json](../results/graphics/1797965695808635300/video_caps_probe.json) |
| **3a. x64 D3D12 inline fixed-edit reconstruction fixture (`--groups 8` & `--groups 1`)** | Pixel parity verified (`207,360` pixels, `0` nonfinite, `0.0` zero-edit diff, `0 > 0.002` scRGB). Added **+0.74 to +1.60 ms p95** frame time (`reconstruct_gpu p95 = 0.724–0.731 ms`), `0` timeouts across all mirrored offscreen & windowed rounds vs `81–84 ms` external DX12 Overlap (`48.6–48.8 ms` with ReShade `Align`). | **Go (`<= 3.0 ms` gate passed)** | [inframe_dx12_fixture.cpp](../tests/inframe_dx12_fixture.cpp), [inframe_lab.py](../scripts/inframe_lab.py), [results/inframe/1797965933023523900/summary.json](../results/inframe/1797965933023523900/summary.json) |
| **3d / 5a / 5b (Previously closed)** | Already built and measured in R17–R22 (`submit_groups`, zero-copy WGC→Vulkan, 281-arm Vulkan LPAC / PDH Node 0 mapping). | **Already Closed** | [R20_DISPLAY.md](R20_DISPLAY.md), [R21_ASYNC_VULKAN.md](R21_ASYNC_VULKAN.md), [R22_VULKAN_LPAC.md](R22_VULKAN_LPAC.md), [R22_VULKAN_CONTENTION_REDUCTION.md](R22_VULKAN_CONTENTION_REDUCTION.md) |
| **4a. Opt-in `DiscardResource` (`--dx12-discard`)** | `100%` pixel-exact (`0` `dx12_replay` diffs, `0` `hybrid_gpu_bench` diffs). Contended `total_gpu_ms p50` unchanged within noise (`1.516/1.521` vs `1.519/1.520 ms`; `1.503/1.498` vs `1.505/1.506 ms` with `host_grid`). | **Keep opt-in only (neutral trim)** | [dx12_hybrid.hpp](../native/dx12_hybrid.hpp), [hybrid_gpu_bench.cpp](../tests/hybrid_gpu_bench.cpp), [results/graphics/r23_discard_study/summary.json](../results/graphics/r23_discard_study/summary.json) |

---

## 1. Item 1 & Item 2: Windows HAGS, Queue Groupings & Dynamic Global Priority

Measured via `native/video_caps_probe.cpp` (`results/graphics/1797965695808635300/video_caps_probe.json`) on Windows 11 ARM64 inbox `d3d12.dll` / `D3D12Core.dll` `10.0.28000.3614`:

- **Registry `HwSchMode`**: `present = true`, `raw_dword = 2` -> **`enabled`** (Hardware-Accelerated GPU Scheduling is active).
- **`D3D12_FEATURE_HARDWARE_SCHEDULING_QUEUE_GROUPINGS` (`60`)**: `hr = 0x00000000` (`supported = true`), **`compute_queues_per_3d_queue = 0`** (the D3D12 compute queue is not grouped onto the 3D hardware scheduling group on this Adreno X2-90 WDDM driver, consistent with R22 PDH measurements showing `DX12 Compute` on Node 4 vs `3D`/Vulkan on Node 0).
- **Dynamic Global Priority (`CreateCommandQueue1` + `ID3D12CommandQueue1`)**:
  - `ID3D12Device9`: `0x00000000` (`S_OK`).
  - `CreateCommandQueue1` with `Flags = 0` (`creator_id = 7f4a8c12-...`): `0x00000000` (`S_OK`) on both `DIRECT` and `COMPUTE`.
  - `CreateCommandQueue1` / `CreateCommandQueue` with `D3D12_COMMAND_QUEUE_FLAG_ALLOW_DYNAMIC_PRIORITY` (`0x2`): **`0x80070057` (`E_INVALIDARG`)** on both `DIRECT` and `COMPUTE`.
  - `QueryInterface(ID3D12CommandQueue1, 3a3c3165-0ee7-4b8e-a0af-6356b4c3bbb9)`: **`0x80004002` (`E_NOINTERFACE`)** on both `DIRECT` and `COMPUTE`.
  - Non-realtime policy: values `>= 18` (`SOFT_REALTIME_*`, `HARD_REALTIME`) are never defined or requested in `native/d3d12_dyn_priority.hpp`.

**Conclusion (Item 2)**: Inbox Windows `28000.3614` `D3D12Core.dll` does not expose `ID3D12CommandQueue1` or `D3D12_COMMAND_QUEUE_FLAG_ALLOW_DYNAMIC_PRIORITY`. Combined with Qualcomm Adreno's `DMA_BUFFER_BOUNDARY` preemption (`0`) and R22's measured null result on `VK_KHR_global_priority`, inbox D3D12 dynamic priority is **No-Go**. Pursuing it further would require redistributing an external DirectX Agility SDK (`>= 1.620.2` / `1.716`-preview) only to test whether Qualcomm's WDDM driver returns `S_FALSE` vs `S_OK`.

---

## 2. Item 3a: Standalone x64 D3D12 In-Frame Reconstruction Fixture

Compiled `tests/inframe_dx12_fixture.cpp` with `x86_64-w64-mingw32-clang++` (runs under Prism x64 emulation, matching real x64 PC games) rendering the identical 32-strip `2880x1800` `R16G16B16A16_FLOAT` HDR scene from `tests/coop_window.cpp` (`loops = 320`, `seconds = 12`). In `inline` mode, the same direct command queue appends 1 closed command list running HexEn's real `psFinal` `reconstruct()` shader (`native/hybrid_shader.hpp`, `action = 7`, `hdr = 1`, `white = 2.0`, `editGain = 1.35`, `lockMode = 1`) over fixed `384x224` FP16 edit + guide textures right before `Present`.

### Pixel Verification (`--verify`)
- `verify_ok = true`, `nonfinite = 0`, `zero_edit_max_abs_diff = 0.0` (exact FP16 identity across `2880x1800` RGBA16F).
- `sampled_pixels = 207,360`, `oracle_over_0_002 = 0`, `oracle_max_abs_err = 0.00195` scRGB, `max_edit_delta = 0.07251`.

### Mirrored Overhead (`8 groups × 320 loops × 12 s` & `1 group × 320 loops × 10 s`, 0 timeouts)

| Series | Arm (Round) | FPS | Frame p50 / p95 / p99 (ms) | Added p95 (ms) | Total GPU p95 (ms) | Reconstruct GPU p95 (ms) | SoC / GPU W |
|---|---|---:|---|---:|---:|---:|---|
| Offscreen (`g=8`) | `baseline` (r0 / r1) | `54.41` / `53.81` | `18.15/19.94/21.38` \| `18.22/20.58/20.88` | — | `19.955` / `20.423` | — | `34.08/29.12` \| `35.47/—` |
| Offscreen (`g=8`) | `inline` (r0 / r1) | `51.82` / `51.50` | `18.80/21.40/21.85` \| `19.35/21.32/22.09` | **`+1.461`** / **`+0.742`** | `21.332` / `21.241` | `0.726` / `0.724` | `34.87/29.26` \| `35.34/29.75` |
| Windowed (`g=8`) | `baseline` (r0 / r1) | `49.63` / `49.63` | `20.07/21.91/22.72` \| `20.09/21.92/22.54` | — | `21.936` / `21.894` | — | `37.27/—` \| `36.60/28.73` |
| Windowed (`g=8`) | `inline` (r0 / r1) | `47.64` / `47.90` | `20.98/22.77/23.29` \| `20.83/22.69/23.24` | **`+0.861`** / **`+0.770`** | `22.729` / `22.712` | `0.730` / `0.731` | `37.74/—` \| `37.47/—` |
| Offscreen (`g=1`) | `baseline` (r0 / r1) | `54.91` / `54.30` | `17.84/19.81/21.16` \| `17.98/20.84/22.20` | — | `19.363` / `20.832` | — | `—` \| `35.94/30.01` |
| Offscreen (`g=1`) | `inline` (r0 / r1) | `51.87` / `51.53` | `18.85/21.41/22.77` \| `19.29/21.65/22.23` | **`+1.596`** / **`+0.805`** | `21.372` / `21.516` | `0.726` / `0.725` | `35.19/—` \| `35.11/—` |

*Scope note*: Windowed `Present(0,0)` ran unattended (locked desktop), while offscreen runs measure pure GPU/queue/fence cost without DWM; both `groups = 8` and `groups = 1` passed all `<= 3.0 ms` added-p95 Go gates with `0` timeouts. Against the external DX12 Overlap overlay on the identical 8-group scene (`81.25–83.63 ms` p95 age in `R21_COOPERATIVE_RESULTS.md`), drawing inline avoids WGC and cross-process WDDM queue wait completely, adding ~`0.8–1.6 ms` (`~4.5–5.3%` throughput cost at `54` FPS) instead of `~60–80 ms` of queue queueing — at the architectural cost of requiring in-process game integration (`3b`/`3c` ReShade add-on + ARM64 NPU IPC).

---

## 3. Item 4a: Opt-In `DiscardResource` (`--dx12-discard`)

Wired `discard_targets` (default `false`) into `Dx12Hybrid` (`native/dx12_hybrid.hpp`) and `--dx12-discard` into `universal_hexagon_overlay.cpp` (only before full-coverage writes to `compact`, `flow`, and non-blit `back` render targets).

- **Parity (`tests/dx12_replay.cpp` `11on12 host grid + discard`)**: `0` changed channels vs `expected`.
- **Contended `2880x1800` GPU benchmark (`tests/hybrid_gpu_bench.cpp` + 4-shader `gpu_pulse` at `78–85` dispatches/s, `warmup=12`, `iters=110`, 2 mirrored rounds, `results/graphics/r23_discard_study/summary.json`)**:
  - `parity`: `0` zero-edit diffs, `0` nonfinite, `0` readback diff bytes, `0.0` reconstruct max abs err, `100.0%` flow match across all 8 runs.
  - `baseline`: `reconstruct p50 = 1.017 / 1.018 ms`, `total_gpu p50 = 1.516 / 1.521 ms`.
  - `dx12_discard`: `reconstruct p50 = 1.026 / 1.017 ms`, `total_gpu p50 = 1.519 / 1.520 ms`.
  - `dx12_host_grid`: `reconstruct p50 = 1.030 / 1.029 ms`, `total_gpu p50 = 1.503 / 1.498 ms`.
  - `dx12_host_grid_discard`: `reconstruct p50 = 1.027 / 1.030 ms`, `total_gpu p50 = 1.505 / 1.506 ms`.

No meaningful latency improvement measured on Adreno X2-90; keep `--dx12-discard` strictly opt-in (`false` by default).
