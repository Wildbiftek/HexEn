# HexEn r32 Per-Path SoC Memory-Traffic Ledger

Reference frame: **`2880 × 1800` HDR FP16 (`RGBA16F`, 8 B/px = 41.47 MB/frame)** on Snapdragon X2 Elite Extreme (`X2E-94-100`, Oryon Gen 3 + Adreno X2-90 + Hexagon V81, QAIRT `2.53.0.261127`, Adreno `32.0.187.1`, FastRPC cached ION Heap 25).

Proxy grids:
- **`1x_640`** (`640 × 360` = `230,400` cells): RGBA16F proxy = `1.84 MB`, U16 32-ch lifted ION input = **`14.75 MB`** (`640×360×32×2 B`), U16 12-ch Hexagon output = `5.53 MB`.
- **`1x_384`** (`384 × 224` = `86,016` cells): RGBA16F proxy = `0.69 MB`, U16 32-ch lifted ION input = **`5.51 MB`**, U16 12-ch Hexagon output = `2.06 MB`.

---

## 1. Per-Frame Data Movement & Ownership Ledger

| Path | Full-Res DDR Read / Write (MB) | Proxy + Flow + Grid Traffic (MB) | Hexagon ION Input / Output (MB) | Host CPU Copies | GPU->CPU->GPU Roundtrips | Synchronization & Coherency | Measured Status |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **DX12 Overlap (Default Async `1x_640`)** | Read `41.47` (proxy) + `41.47` (draw) / Write `41.47` (swapchain) = **`124.4 MB`** | Proxy write `1.84` (Node 1) -> Readback `1.84` (CPU) -> Guide+Edit upload `3.69` + Flow `0.15` = **`7.52 MB`** | CPU NEON lift writes `14.75` ION (Heap 25) -> HTP reads `14.75`, writes `5.53` -> CPU NEON decodes `5.53` -> `3.69` | **2** (proxy readback + NEON lift->ION) | 1 (proxy->CPU->NPU->upload) | D3D12 `COMPUTE` (Node 1) escapes Node-0 3D backlog (`0.40 ms` multi-pass, `13.4 ms` p95 heavy 3D); FastRPC ION cached | **Verified production default** (`age95 14.5 ms` Sync, `~5.7 ms` NPU pickup in Clair Obscur) |
| **Pure Vulkan 1.4 Apex (Async `1x_640`, ION Lift ON)** | Read `41.47` (proxy) + `41.47` (draw) / Write `41.47` (swapchain) = **`124.4 MB`** | **`compactImg` + `flowImg` stay in 8 MiB on-chip GMEM** (`VK_QCOM_tile_memory_heap`, **`0 MB` DDR** when single-submit; `1.84 MB` UBWC when split) + `vkCopyMemoryToImage` upload `3.69 MB` | **GPU writes `14.75 MB` directly into Heap 25 ION (`mt=4` `HOST_COHERENT`, `0` CPU lift copy)** -> HTP reads `14.75`, writes `5.53` -> CPU NEON decodes `5.53` -> `3.69` | **0** on NPU input (`1` host-copy upload on output) | 0 on input; 1 on output decode | `VK_EXT_external_memory_host` (`mt=4`, `vis=1, coherent=1`, `0` cache maintenance, `0` diffs across V81); **Caveat:** Adreno `32.0.187.1` serializes Vulkan `fam1` onto WDDM Node 0 (`25.2–26.4 ms` p95 under heavy 3D) | **Verified** (`0` ION mismatches; `pack_ms` drops to `0.03 ms`; Tier-1 contention auto-offloads lift to Oryon NEON when Node-0 wait `>= 3.5 ms`) |
| **Vulkan 1.4 Apex + `--vk-framewarp` (Async `1x_640`, 30→60 Hz)** | Real: `124.4 MB`. Midpoint fill: Read `41.47` + Write `41.47` = **`82.9 MB`** | **GMEM evicted (`compactTileAllowed=false, flowTileAllowed=false`)** so `present_fill()` can sample `compactImg`/`flowImg` in a separate submit: `+3.9 MB` DDR/real frame + `0.33 MB` R8 luma pyramid (`vk_flow_steps`) | Same as Pure Vulkan (`14.75` GPU ION lift + `5.53` HTP out) | **0** on input; `14 KB` host-cached short-step readback | Same as Pure Vulkan | Refresh-phase-aware `VkSlipPacer` snaps fill to `v_mid`, strictly `>= v_real + 0.5 ms` | **Verified via PresentMon** (`52.03` confirmed FPS from `30.02` FPS source, `0` displaced real frames, `0.402 J/confirmed display` vs `0.689 J` OFF) |
| **Vulkan + `--vk-dx12-input` (Windows Contention Bridge, opt-in)** | `124.4 MB` | DX12 Node-1 Compute writes `1.84 MB` (`CopyReadback` or `DirectCpuVisible` L0 UMA) -> CPU lifts `14.75 MB` ION -> Vulkan draws `3.69 MB` | CPU NEON lift `14.75` + HTP out `5.53` | **2** (DX12 readback + NEON lift) | 1 | Trades GPU ION lift (`0` CPU lift) to bypass Vulkan Node-0 pre-NPU stall via DX12 Node 1 (`13.4` vs `26.4 ms` p95) | **Verified offline** (`<= 1` FP16 ULP parity); live *Clair Obscur* KEEP/DROP gate queued |
| **Vulkan 1.4 Matched Sync + `--vk-sync-overlap` (`1x_384` / `2x_320_384`)** | `124.4 MB` | Resident-guide draw skips guide upload (**edit-only `0.69 MB` upload** via `vkCopyMemoryToImage`!) | GPU ION lift `5.51 MB` (`--vk-sync-ion-lift`) or CPU NEON lift `5.51 MB`; HTP out `2.06 MB` | **0** (`--vk-sync-ion-lift`) or **1** | 0 on input; edit-only on output | 3-slot ticketed ring overlaps next capture+proxy with active Hexagon V81 execution | **Verified on 60 FPS HDR AC (`2x_320_384`)**: `+34.4%` (`57.70/s`, `age95 -3.06 ms`); `+35.0%` (`57.99/s`) with ION lift |

---

## 2. Verified Silicon Constraints & Rejected / Deferred Zero-Copy Paths

1. **Native `QNN_MEM_TYPE_DX12` on Hexagon V81 (`r30` result — preserved):**
   - `QnnMem_register(QNN_MEM_TYPE_DX12)` succeeded on QNN GPU but failed (`0x1f41` / unsupported) on `QnnHtp` V81 across committed default, shared, UMA, and NT-handle DX12 resources. Do not revisit unless a newer QAIRT SDK / HTP stub documents DX12 HTP zero-copy.
2. **Vulkan Bidirectional ION (`vk_bidir`) Output Decode (Deferred — consciously NOT rushed into r32):**
   - `r19`/`r30` proved `0`-host-copy bidirectional ION (`9.25 ms` total p50, `0` U16 diffs) in the isolated bridge lab.
   - However, moving temporal/white-point/tone/structure decode from Oryon NEON (`~0.35 ms` CPU, `0` GPU queue residence) onto Adreno compute would add a **Node-0 GPU compute pass** right on the critical path between Hexagon completion and overlay draw — which our `vk_queue_contention_probe` just proved suffers **`25.2–26.4 ms` p95 stalls** behind heavy 3D games on driver `32.0.187.1`. Keeping decode on Oryon NEON + `vkCopyMemoryToImage` (`0.03–0.35 ms`) is strictly better for latency and game FPS until Qualcomm exposes true WDDM Node-1 async compute in the Vulkan ICD.
3. **Concrete Future Memory Win Identified (`--vk-framewarp` GMEM reclamation):**
   - Today `vulkan_apex.cpp` forces `flowTileAllowed = false` whenever `enable_framewarp = true`, evicting `flowImg` (`~0.15 MB`) and `compactImg` (`1.84 MB`) out of the 8 MiB `VK_QCOM_tile_memory_heap` on every real frame even while Framewarp is idle/standby.
   - Keeping `compactImg` persistent is required for `present_fill()`, whereas `flowImg` is only read during `reconstruct` and `present_fill()` (only when `regional & 4`). Future r33 work can keep `flowImg` in GMEM whenever Framewarp is in standby or zero-flow mode (`~1.8–3.9 MB`/frame DDR savings).
