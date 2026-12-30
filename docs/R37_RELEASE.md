# HexEn r37 · Downforce

[Download r37 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261230-r37) · [Keep r36 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261229-r36)

```text
  // HEXEN R37 · DOWNFORCE               [228 LIVE AC ARMS | 2 ENGINES | 0 FAULTS]
  ────────────────────────────────────────────────────────────────────────────────
   BG ORYON FLOW    [UE5  ] ████████████  -21.5% PAN ERR | 0 GPU SUBMITS | 0/7 REG
   BG ORYON FLOW    [KCD2 ] ████████████  -9.5%  PAN ERR | 0.10ms CALLER | 0/32 REG
   DX12 > TIER-2    [KCD2 ] ████████████  99.3% DX12 ON  | -47.1ms AGE95 | 7/7 (30s 7a)*
   DX12 > TIER-2    [UE5  ] ████████████  2.38ms PICKUP  | -68.2ms AGE95 | 7/7 (7a & 7b)
   FW POWER SHED    [KCD2 ] ████████████  +7.31 GAME FPS | -54.2ms cAge  | FIXED
  ────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (default) | Vulkan: shed-cpu-steps + dx12>T2 + pace auto
```

**r36 popped the wing open for `+9 FPS` down the straight. r37 puts the grip straight back under the floor.**

In **r36 · Active Aero**, shedding Vulkan's GPU flow steps under heavy Adreno Node-0 load recovered `+9 FPS` in CryEngine and smashed UE5's `75 ms` frame-gap cliff — but running without a rear wing leaves the car skating through fast camera sweeps. In **r37 · Downforce**, we ran **228 live AC arms** (`228/228 VALID`, `0` Vulkan faults, `0` DX12 timeouts, `0` DX12 backoffs on frozen commit `e9c8c69`) across **CryEngine** (*Kingdom Come: Deliverance II*) and **Unreal Engine 5** (*Clair Obscur: Expedition 33*) with PresentMon display confirmation and a foreground-guarded rotating camera rig (`--camera-macro orbit`), diagnosed *why* GPU flow steps stalled Adreno and *where* Pure Vulkan's 23–31 ms pickup delay actually lives, and bolted four big upgrades onto the chassis (every promoted default keeps a clean `--no-*` opt-out):

1. **Background-Thread Oryon Optical Flow (`--vk-shed-cpu-steps`, Default ON — `8d2576f`, `a25ebf3`, `e9c8c69`):**
   - **What Step 2 proved:** Even *without* the catch-up shader, submitting the `0.20 ms` GPU flow-step work as a 2nd `VkSubmitInfo2` batch (`subs[1]`) with its own `stepDoneSem` semaphore onto saturated Adreno Node-0 cost *KCD II* **`−6.48` game FPS** (`41.13 → 34.52 FPS`) and doubled stalled draws (`recon > 10 ms`: `15.4% → 31.3%`). Running steps on Oryon CPU kept the full `41.16 FPS`, and an initial inline CPU version proved the visual win (`−11%` bad moving tiles) but added `1.01 ms` p50 to the main render thread (`+1.69 ms` age50 / `+3.10 ms` cAge95).
   - **The Downforce floor:** `AsyncCpuStepWorker` runs the 3-level SAD optical-flow step (`0.82 ms` p50 / `1.31 ms` p95) **completely off the main thread** via a post-present idle-window early kick (only `~0.10 ms` NEON L0 luma extract on the caller thread) and uploads compact `16 KB` `RG16_SNORM` flow vectors straight into a host-coherent Vulkan SSBO ring consumed by Adreno's `flowCatchupPipe` — **zero extra GPU submits, zero pipeline rebuilds, zero GPU preemption tax**.
   - **Live rotating-camera proof (`orbit dx=6`, `--eval-motion-match 8`, 6×30 s mirrored):**
     - **Unreal Engine 5 (*Clair Obscur*, `e9c8c69`):** Cuts moving-tile panning error **`−21.48% [−23.16, −19.79]`** (`68.84% → 47.53%`) on Shipped Defaults (`0/7` primary regressions; `game_fps 23.80→23.79` NML, `dispFPS 24.34→24.33` NML, `gpu_w −0.04 W` IMPROVED) and **`−14.95%`** (`71.47% → 55.83%`) on Pure Vulkan (`0/32` regressions).
     - **CryEngine (*KCD II*, `a25ebf3`):** Cuts moving-tile panning error **`−9.48% [−13.35, −5.61]`** (`55.49% → 46.61%`) on Shipped Defaults with **`0/32` regressions** (`game_fps 41.85→41.89` NML, `dispFPS 41.03→40.91` NML, `age95 76.6→76.8 ms` NML, `pickup 10.9→10.7 ms`), and **`−10.76%`** on Pure Vulkan (`--no-vk-shed-cpu-steps` opt-out).
2. **Healthy DX12 Node-1 Compute Now Beats Tier-2 Single-Submit Above 42 FPS (`1be0f42`, `b2c75bc`):**
   - **What Step 3 proved:** After r36's flow shedding lifted *KCD II* past 42 FPS, `auto` was yielding to Tier-2 single-submit (`ss=96%`), leaving `26–28 ms` pickup on the table even though DX12 Node-1 compute now passes **7/7 primary** (`+3.22 fresh/s`, `−56.0 ms` age95, `−51.8 ms` cAge95, `−8.7 ms` gap95, `+1.14` game FPS!).
   - **The routing shift:** `--vk-dx12-input auto` now keeps healthy DX12 compute active ahead of Tier-2 single-submit across all frame rates, with post-shedding backoff retuned to `max_miss_rate = 30%` / `max_service_p50_ms = 7.5 ms` (still backing off cleanly if Node-1 actually saturates, while Pure Vulkan `--vk-dx12-input off` remains one flag away for Android/Linux parity and driver testing).
   - **Frozen `e9c8c69` Step 7 payoff (`0` backoffs across BOTH games!):**
     - ***KCD II* Async `1x_640` (`7a`, 6×30 s):** **`PRIMARY GATE: PASS` (7/7 primary + 3/3 picture vs `vk_off` on the 30 s `7a` test)** — `99.3%` DX12 active, `0` backoffs, `fresh/s +2.03` (`28.48 → 30.79/s`), `age95 −47.14 ms` (`125.6 → 78.5 ms`), `cAge95 −37.77 ms` (`183.0 → 145.5 ms`), `pickup50 −16.09 ms` (`27.6 → 11.7 ms`), `long_gap −4.04%`, `gpu_w −0.24 W`, `badMov −3.18%`, `gaveUp −0.90%`. *(**Note — 90 s `7b` failed 2 of 7:** in still-scene `7b` 6×90 s, `vk_ship` kept `99.8%` DX12 / `0` bo and cut `age95 −45.9 ms` / `pickup −16.7 ms` while failing `dispFPS −1.47` and `J/disp +0.043` vs Pure Vulkan's 98.7% Tier-2.)*
     - ***Clair Obscur* Async `1x_640` (`7a` 6×30 s & `7b` 6×90 s):** **`PRIMARY GATE: PASS` on BOTH `7a` (7/7 + 3/3 picture) and `7b` (7/7)!** `98.7–99.6%` DX12 active, **`0` backoffs**, `pickup50 31.4 → 2.38 ms`, `fresh/s +6.83` (`14.65 → 21.54/s`), `age95 −68.20 ms` (`158.8 → 88.8 ms`), `cAge95 −67.88 ms`, `gap95 −7.74 ms`, `dispFPS +0.30`, `J/disp −0.028`, `badMov −7.50%`! In `7a`, Vulkan Shipped also beat DX12 Overlap (paired 95% CI excludes 0) on `fresh/s` (`+4.79`), `age95` (`−99.7 ms`), `cAge95` (`−92.9 ms`), `gap95` (`−9.01 ms`), `pickup50` (`−18.1 ms`), `gpu_w` (`−0.37 W`), `J/fresh` (`−0.66`), and `gaveUp%` (`−3.06%`), while DX12 Overlap won `game_fps` (`+0.95`) and `dispFPS` / `J/disp` tied (`NO MEANINGFUL LOSS`).
3. **Pure-Vulkan 6-Stage Pickup Forensics (`2de3f70`) & Framewarp Power-Gate Shedding Fix (`61d222e`):**
   - Instrumented all 6 stages from capture to Hexagon V81 launch (`pickup_breakdown`): proved **`gpu_queue_wait_ms` on Adreno Node-0 is 93.3% of Pure Vulkan's pickup delay in *Clair Obscur*** (`29.28 ms` p50 / `90.62 ms` p95 out of `31.38 ms`; `proxy_gpu_ms` is only `0.22 ms`, idle worker wakeup is `0.02 ms`) and `10.68 / 65.65 ms` in *KCD II*, collapsing to `0.34–0.36 ms` on DX12 Node-1 compute. Even though Windows Adreno `32.0.187.1` exposes 3 Vulkan queue families (`qf0[GCTSP,4]`, `qf1[CT,1]`, `qf2[S,1]`, all `LOW|MEDIUM|HIGH`), its Windows ICD still serializes `qf1` behind 3D work on WDDM Node 0; whether Android/Linux Adreno Vulkan drivers schedule `qf1` independently without this wait is **unverified** until confirmed on a real device report.
   - Fixed a subtle Step 5 bug where passing `--vk-framewarp` disabled flow shedding even when Framewarp was **power-gated (`> 45 W`) or governor-vetoed** — previously costing *KCD II* **`−7.31` game FPS** (`39.99 → 32.99`) and `+54.2 ms` cAge95 for zero fills. Shedding now stays active whenever Framewarp is vetoed or power-gated (`--vk-shed-hold-ms` optional hysteresis knob + `vk_flow_shed_switches` counter, proving `1` clean switch/run and zero flapping).
4. **Universal Final-Field Motion-Match Scorer (`--eval-motion-match`) & Rotating Camera Rig (`fd47faa`, `0e69f1c`, `e68939b`):**
   - Opt-in (`0.00 ms` when off) post-alignment patch-matching evaluator that scores moving vs still tiles and gave-up tiles identically across matchers (exact drawn frame `t` `umaProxy` on Vulkan) plus a foreground-guarded `--camera-macro orbit` generator so picture regressions can never hide behind speed gains again.
   - Confirmed `--dx12-foveate-area` stays **default ON** (`--no-dx12-foveate-area` opt-out) after Step 6 *KCD II* measurement on the faster `e27fa35` shader (`−1.01` game FPS / `−0.96` dispFPS / `+0.025` J/disp trade for `−92.2%` edge shimmer suppression).

---

## Live AC Scoreboard (Frozen `e9c8c69`, `2880×1800` HDR 120 Hz, AC, PresentMon)

Full per-arm tables, paired 95% CIs, 6-stage pickup breakdown, Option A ablations, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R37_VALIDATION_AND_FINDINGS.md](R37_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r37_clair_summary.json](benchmarks/r37_clair_summary.json), [r37_kcd2_summary.json](benchmarks/r37_kcd2_summary.json)).

| Game & Suite (6 mirrored blocks, `e9c8c69`) | Mode / Preset | Arm | Game FPS | dispFPS | fresh/s | age p50 / p95 (ms) | cAge p95 (ms) | gap p95 (ms) | Long gap `>1.5×` | pickup p50 (ms) | J/disp | Bad Mov % | DX12 % (`bo`) |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| ***Clair Obscur*** (`7a` 30 s, `orbit`) | Async `1x_640` | `vk_off` (Pure VK) | `23.80` | `24.00` | `14.65` | `91.2 / 158.8` | `247.4` | `78.4` | `13.5%` | `31.38` | `1.967` | `55.13%` | `0.0%` (`0`) |
| ***Clair Obscur*** (`7a` 30 s, `orbit`) | Async `1x_640` | **`vk_ship` (r37)** | **`23.75`** | **`24.26`** | **`21.54`** | **`49.1 / 88.8`** | **`177.8`** | **`70.6`** | **`8.6%`** | **`2.38`** | **`1.935`** | **`47.28%`** | **`98.7%` (`0`)** |
| ***Clair Obscur*** (`7a` 30 s, `orbit`) | Async `1x_640` | **`dx12_overlap`** | **`24.73`** | `23.71` | `15.77` | `88.8 / 206.0` | `290.5` | `81.7` | `12.0%` | `21.53` | `1.970` | `12.46%*` | `n/a` |
| ***Clair Obscur*** (`7b` 90 s, still) | Async `1x_640` | `vk_off` (Pure VK) | `24.48` | `24.37` | `15.43` | `88.1 / 155.7` | `242.1` | `75.9` | `13.4%` | `30.96` | `1.983` | `n/a` | `0.0%` (`0`) |
| ***Clair Obscur*** (`7b` 90 s, still) | Async `1x_640` | **`vk_ship` (r37)** | **`24.55`** | **`24.71`** | **`22.01`** | **`46.7 / 88.7`** | **`190.3`** | **`71.9`** | **`8.8%`** | **`2.65`** | **`1.968`** | `n/a` | **`99.6%` (`0`)** |
| ***Clair Obscur*** (`7c` 30 s, still) | Sync `1x_384` | `vk_ship` (r37) | `24.12` | `24.52` | `23.95` | `14.6 / 37.5` | `136.3` | `59.8` | `6.2%` | `n/a` | `1.852` | `n/a` | `98.9%` (`0`) |
| ***Clair Obscur*** (`7c` 30 s, still) | Sync `1x_384` | **`dx12_sync`** | **`25.61`** | **`25.84`** | **`25.37`** | **`12.3 / 14.4`** | **`81.5`** | **`56.0`** | `7.8%` | `n/a` | **`1.786`** | `n/a` | `n/a` |
| ***KCD II*** (`7a` 30 s, `orbit`) | Async `1x_640` | `vk_off` (Pure VK) | `41.88` | `41.26` | `28.48` | `76.1 / 125.6` | `183.0` | `53.4` | `25.6%` | `27.62` | `1.272` | `51.05%` | `0.0%` (`0`) |
| ***KCD II*** (`7a` 30 s, `orbit`) | Async `1x_640` | **`vk_ship` (r37)** | `41.53` | `40.69` | **`30.79`** | **`55.6 / 78.5`** | **`145.5`** | **`51.3`** | **`20.9%`** | **`11.67`** | `1.294` | **`47.73%`** | **`99.3%` (`0`)** |
| ***KCD II*** (`7a` 30 s, `orbit`) | Async `1x_640` | **`dx12_overlap`** | **`46.22`** | **`44.77`** | **`34.84`** | `55.9 / 75.5` | **`118.8`** | **`40.1`** | **`11.1%`** | `13.39` | **`1.200`** | `3.99%*` | `n/a` |
| ***KCD II*** (`7b` 90 s, still)† | Async `1x_640` | `vk_off` (Pure VK) | `46.14` | **`44.92`** | `29.43` | `70.0 / 116.5` | `168.8` | `40.7` | `32.7%` | `26.43` | **`1.112`** | `n/a` | `0.0%` (`0`) |
| ***KCD II*** (`7b` 90 s, still)† | Async `1x_640` | **`vk_ship` (r37)** | `44.98` | `43.34` | **`30.80`** | **`49.6 / 70.6`** | **`136.3`** | `41.6` | `30.8%` | **`9.64`** | `1.159` | `n/a` | **`99.8%` (`0`)** |
| ***KCD II*** (`7c` 30 s, still) | Sync `1x_384` | `vk_ship` (r37) | `42.64` | `43.05` | `42.30` | `14.4 / 44.3` | `108.7` | `45.2` | `19.1%` | `n/a` | `1.046` | `n/a` | `99.4%` (`0`) |
| ***KCD II*** (`7c` 30 s, still) | Sync `1x_384` | `dx12_sync` | **`51.76`** | `41.11` | `40.75` | **`12.2 / 20.3`** | **`60.1`** | `46.4` | `18.8%` | `n/a` | `1.154` | `n/a` | `n/a` |

*\*DX12 Overlap `--eval-motion-match` scores against the `t−1` readback proxy, whereas Vulkan scores against the exact drawn frame `t` (`umaProxy`); compare `Bad Mov %` within Vulkan (`vk_ship` vs `vk_off` and BG Option A vs Shed).*
*†In KCD II still-scene `7b` (6×90 s), `vk_ship` improves `fresh/s` (`+1.31`), `age95` (`−45.9 ms`), `cAge95` (`−33.1 ms`), and `pickup50` (`−16.7 ms`) while trading `dispFPS −1.47` (`REGRESSED` vs `1.35` limit) and `J/disp +0.043` (`REGRESSED` vs `0.033` limit) against Pure Vulkan's 98.7% Tier-2.*

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Defaults:** `Auto → DX12 Overlap` (DX12 renderer untouched), `1x_640` preset, Windows Vulkan `--vk-shed-cpu-steps` **ON** (`--no-vk-shed-cpu-steps` opt-out), `--vk-dx12-input auto` (`copy`, `4 ms` draw wait, preferred over Tier-2, `30%` post-shedding backoff; `--vk-dx12-input off` for Pure Vulkan), `--vk-contend-shed-flow` ON (including when Framewarp is vetoed/power-gated), `--vk-pace-before-capture auto` (O(1) `w=240`) ON, `--foveate-area` ON, `--dx12-foveate-area` ON (`--no-*` opt-out for every default).
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Checks:** **4/4 `--verify-*` parity self-checks PASS** (`0` ION diffs), **5/5 idle-GPU Adreno/WARP hardware sanity suites PASS** (`240/240` Adreno GPU timestamps, `0` false Tier-1/2 triggers at 24/60/120 FPS), **all Python & C++ unit tests PASS** (including `AsyncCpuStepWorker` bit-exact parity + reset), and **`scripts.verify_project_health` PASS** (zero bundled weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r36 drop straight in with **no reconversion required**.
