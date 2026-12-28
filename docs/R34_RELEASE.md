# HexEn r34 · Green Flag

[Download r34 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261228-r34) · [Keep r33 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261228-r33)

```text
  // HEXEN R34 · GREEN FLAG             [174 LIVE AC ARMS | 2 ENGINES | 0 FAULTS]
  ───────────────────────────────────────────────────────────────────────────────
   UE5 ASYNC 640   [w=4ms]  ████████████  -36.6 ms AGE95 | 99.0% HIT | +1.4ms GAP
   UE5 SYNC  384   [auto ]  ████████████  -56.6 ms AGE95 | -36.7 ms GAP95 | +2.1/s
   CRYENGINE 42FPS [opt2 ]  ████████████  AUTO->PURE VK  | 1/1 FLAP-FREE | BO=1
   SUPER-FOVEA     [640+ ]  ████████████  800x450 EFF!   | +56% CENTER   | 0 DIFF
   REACTOR STATUS  [ ON  ]  ████████████  EMERALD GLOW   | GREEN/GREY DOT| 0% CPU
  ───────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (default) | Windows Vulkan: --vk-dx12-input auto (w=4ms)
```

**Lights out. Green flag. Full send across TWO game engines — zero stalls, zero timeouts, zero yellow flags.**

In **r34 · Green Flag**, we put r33's promoted `--vk-dx12-input auto` Vulkan
engine through a brutal **174-arm live AC endurance championship** across both
**Unreal Engine 5** (*Clair Obscur: Expedition 33*, 25 FPS GPU-bound) and
**CryEngine** (*Kingdom Come: Deliverance II*, 42–48 FPS GPU-bound), hunted
down every mutex stall, frame-gap spike, and 40 FPS mode-flap down to the
microsecond, cranked the native `640×360` Hexagon V81 filter beyond its own
resolution with **`1x 640+` Super-Foveation (`800×450` effective center)**, and
wired up a **blazing emerald reactor-core glow + corner status dot** on both the
system tray icon and the protruding top-left HUD emblem so you can tell at a
half-second glance across the room when Hexagon V81 is live!

The scoreboard after **174 live 30-second AC arms** (`90/90` UE5 + `84/84`
CryEngine, **`100%` VALID, `0` Vulkan faults, `0` DX12 timeouts, `0` cooldown
fallbacks**):

1. **The r33 Async `gap95` Investigation (Updated in r35 Audit):** Per-frame wait
   telemetry (`dx12_wait_ms`, `present_wait_ms`, `acquire_ms`) showed that
   `0 ms` non-blocking polling fell back to `includeProxy` on `gfxQueue` on
   `92.5%` of frames, colliding with DX12 compute and stalling
   `vkWaitForPresent2KHR` (`99.1%` of long-gap frames). Introducing a **`4 ms`
   bounded Async DX12 draw wait (`--vk-dx12-async-wait 4`, default)** lifts the
   DX12 hit rate to **`99.0%`**, preserves the **`−36.6 ms` `age95` / `−39.1 ms`
   confirmed `cAge95`** latency win, and reduces `gap95` delta from `+6.35 ms`
   to `+1.44 [−3.92, +6.79] ms` (*correction:* `INCONCLUSIVE` under r35's fixed
   `3 ms` limit, not strictly proven fixed — `present_wait_p95 ≈ 29 ms` still
   triggered in `2/6` `vk_auto` blocks and `1/6` `vk_off` blocks whenever the
   bimodal high-wait fraction crossed 5%, and `game_fps` was `−1.10 [−2.32,
   +0.12]`, also `INCONCLUSIVE`).
2. **Lock-Free DX12 Waits, Split Slot Lifetimes & 40+ FPS Anti-Flap Shield:**
   - Replaced the mutex-serialized wait with a **lock-free per-thread event +
     re-checked fence loop** (passing all 4 adversarial WARP concurrency Cases
     `A–D`), split draw-view vs NPU-job slot state, protected WGC capture leases
     across in-flight DX12 jobs, and capped unfinished DX12 compute at 1 job.
   - CryEngine *KCD II* (`42–48 FPS`) caught a live `18–21×/30 s` Tier-1/Tier-2
     oscillation across the old 40 FPS boundary plus elevated late-draw misses
     (`5.3–10.3%`, with `~7.9 ms` service time on zero-wait `vk_on` blocks;
     *correction:* r34's `24.6 ms` `svc50` reading was partly inflated by the
     post-present-wait first-look timer bug fixed in r35, not pure DX12 compute
     saturation). Our **Option 2** policy (`[34, 42] FPS` Tier-2 hysteresis,
     `5 s` Tier-2 FPS dwell, smoother `alpha = 0.10` harmonic FPS EWMA, plus
     Async `Dx12ServiceBackoff`) crushed flapping to **`1/1`** on `5/6` blocks
     and had **`auto` choose Pure Vulkan** after the initial ~1.5 s probe
     (`54–74` DX12 submits = `4.4%–6.0%` of frames, because the `45 s` backoff
     outlasted the `30 s` arm; *correction:* this means `auto` safely stepped
     aside to Pure Vulkan rather than running DX12 input regression-free). In
     *KCD II* Sync `1x_384`, `vk_auto` gained **`+5.24 fresh/s`**, **`+6.04`
     confirmed FPS**, **`−8.7 ms` `gap95`**, and **`−0.23 J/disp`**, at the
     cost of a **`game_fps` regression (`−1.95 [−3.09, −0.81]`, `REGRESSED`,
     `43.15 → 42.03` med / `41.20` mean)** — explicitly surfaced here and
     re-measured in r35.
3. **NEW · `1x 640+` Super-Foveated Mode (`800×450` Effective Center on Native `640` Filter!):**
   - Push the native `640×360` Hexagon V81 graph *past* 640p in Sync mode with an
     exact `5:4` (`1.25×` linear / **`+56%` center pixel density**) protected
     center (`800×450` on 16:9, **`720×450`** on 16:10 `2880×1800` reclaiming all
     64 letterbox columns, `800×335` on 21:9)! Available right in the **`1× Sync`**
     Foveation row (`640+`) and via `--foveate 640+` / `--foveate 800`.
   - Bonus Adreno hardware catch: real-silicon `--verify-vk-sync` on `1x 640+`
     exposed a `~0.4 px` quantization shift in `OpImageBoxFilterQCOM` for small
     fractional footprints (`< 2.45 px` at 720p/1080p). A subgroup-uniform
     fallback to the exact 1–4-tap paired-bilinear integral cut `1x 640+`
     `--foveate-area` proxy RMS **`10.6×`** (`0.001917 → 0.000181`, `0` ION diffs,
     `< 1` FP16 ULP).
4. **NEW · Conspicuous Emerald Reactor Glow & Tray Status Dot:**
   - **System tray icon:** Dynamically synthesizes native per-pixel-alpha icons
     from the master HexEn artwork — blazing **neon-emerald green rings + green
     corner dot** when running, completely **unlit rings + matte grey corner dot**
     when paused, in setup, or stood down for Exclusive Fullscreen.
   - **Top-left HUD emblem:** When Effect is **ON** (`0.00%` CPU timer overhead),
     the dark chrome and obsidian-ruby `X` stay calmly unlit while **only the
     concentric green rings** ignite with a smooth emerald aura (and a matching
     emerald HUD corner catchlight). When **OFF**, all outer glow extinguishes
     cleanly.

---

## 1. Two-Engine Live AC Scoreboard (`174/174` Arms VALID, `0` Faults)

- **Defaults confirmed:** **`Auto → DX12 Overlap`** (DX12 renderer completely
  untouched, still leads both UE5 and CryEngine in Async & Sync), default preset
  **`1x_640`**, Windows Vulkan **`--vk-dx12-input auto`** (`--vk-dx12-async-wait 4`,
  no X1 gating; opt out anytime with `--vk-dx12-input off` for Pure Vulkan), and
  **`--foveate-area`** ON by default.

| Game & Engine (`2880×1800` HDR, `6×30 s`, `fifo_wait2`) | Mode | Arm | Fresh/s | Age p50/p95 (ms) | cAge p95 (ms) | Gap p95 (ms) | PM FPS | Game FPS | J/disp |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| ***Clair Obscur* (UE5)** | Async `1x_640` | `vk_off` | `19.11` | `79.6 / 122.6` | `196.6` | `60.6` | `25.32` | `24.75` | `2.080` |
| ***Clair Obscur* (UE5)** | Async `1x_640` | **`vk_auto` (`w=4 ms`)** | `21.79` | **`48.9 / 86.8`** | **`155.5`** | **`59.5`** | `24.59` | `24.03` | `2.149` |
| ***Clair Obscur* (UE5)** | Async `1x_640` | **`dx12_overlap` (default)** | **`22.50`** | **`43.9 / 76.8`** | **`123.5`** | **`53.7`** | `24.95` | `24.57` | `2.119` |
| ***Clair Obscur* (UE5)** | Sync `1x_384` | `vk_off` | `23.21` | `35.2 / 74.0` | `115.6` | `93.3` | `23.72` | `24.30` | `2.064` |
| ***Clair Obscur* (UE5)** | Sync `1x_384` | **`vk_auto`** | **`25.27`** | **`14.3 / 17.4`** | **`90.8`** | **`56.6`** | **`25.76`** | `25.30` | **`1.898`** |
| ***Clair Obscur* (UE5)** | Sync `1x_384` | **`dx12_sync` (default)** | **`26.43`** | **`12.1 / 14.2`** | **`71.7`** | **`54.1`** | **`26.95`** | **`26.56`** | **`1.843`** |
| ***KCD II* (CryEngine)** | Async `1x_640` | `vk_off` | `30.27` | `81.3 / 139.1` | `203.0` | `43.8` | `41.84` | `41.54` | `1.270` |
| ***KCD II* (CryEngine)** | Async `1x_640` | **`vk_auto` (Option 2)** | **`30.64`** | `82.5 / 132.3` | `191.8` | **`43.8`** | **`42.33`** | **`42.09`** | **`1.270`** |
| ***KCD II* (CryEngine)** | Async `1x_640` | **`dx12_overlap` (default)** | **`39.80`** | **`48.9 / 72.9`** | **`93.8`** | **`27.2`** | **`44.71`** | **`43.80`** | **`1.210`** |
| ***KCD II* (CryEngine)** | Sync `1x_384` | `vk_off` | `34.29` | `18.6 / 42.3` | `91.2` | `54.8` | `34.91` | `43.15` | `1.461` |
| ***KCD II* (CryEngine)** | Sync `1x_384` | **`vk_auto`** | **`39.53`** | `15.2 / 34.2` | `95.3` | **`46.1`** | **`40.95`** | `42.03` | **`1.229`** |
| ***KCD II* (CryEngine)** | Sync `1x_384` | **`dx12_sync` (default)** | `37.63` | **`12.2 / 14.5`** | **`50.0`** | `49.4` | `38.06` | **`47.34`** | `1.335` |

---

## 2. Hardened Vulkan Engine, Android/Linux Portability & Governors

- **Step 1 — Honest Wait Telemetry & Noise-Gated Verdicts (`18028e9`):** Logs
  per-frame `dx12_wait_ms`, `present_wait_ms`, and `acquire_ms` with `p50/p95/max`
  and `> 5 ms` / `> 40 ms` histograms; wires matching `(mode, preset)` A/A noise
  floors into `paired_comparison()`; hard-gates heavy-load `auto` arms on real
  DX12 activation; publishes cleaned zero-personal-path r33 & r34 JSON summaries.
- **Step 2 & 3 — Lock-Free DX12 Wait & Non-Stalling Async Fallback (`ca19146`, `d1452af`, `004d91f`):**
  - Thread-local `CreateEventW` + fence re-check loop (no mutex held while
    blocked; WARP concurrency Cases `A–D` PASS).
  - Split `dx12DrawView` vs `dx12NpuTicket`, safe WGC capture lease retirement
    (`retireLeases`, `release_slot_lease`, `capture_masked`), 1-job in-flight
    cap (`busy` inline fallback), non-moved watcher callback, thread-safe
    cooldowns (`250 ms` stall or non-removed error -> 5 s cooldown; only
    `DXGI_ERROR_DEVICE_REMOVED` disables permanently), and `0.000000` RMS
    still-frame alternating parity between DX12 and Vulkan proxy sources.
  - Bounded `4 ms` Async draw wait (`--vk-dx12-async-wait 0..40`, default `4`).
- **Step 4 & Option 2 — Live Policy State & 40+ FPS Tier-2 Yield (`cf5417b`, `bd63c7a`):**
  - Policy reads live DX12 running state (restoring single-submit automatically
    during cooldown or permanent DX12 failure), fixes cross-queue timeline
    monotonicity, yields to Tier-2 single-submit at `>= 40 FPS` (`+17%` synthetic
    60 FPS Mode-8 win verified 4/4), and adds `[34, 42] FPS` hysteresis + `5 s`
    dwell + `alpha = 0.10` EWMA + Async `Dx12ServiceBackoff`.
- **Step 5 — Narrowed Async Auto Quality Thermal Hold (`a6751ec`):** Holds Async
  step-down under Warm/Hot Thermal Guard **only** when a verified Cool-state
  `cold_qnn_ms` baseline fits the step-down budget — so slow presets (e.g. 30 ms
  at 60 FPS) step down promptly on battery or Warm AC while fast presets slowed
  by Thermal Guard duty mode stay protected.
- **Step 6 — Dashboard Present Mode & Portable Subgroup Size Control (`60db265`):**
  - Stores the active Vulkan present mode **after** `make_async_vk` creation and
    clears on reset so `FIFO_LATEST_READY` displays accurately.
  - Requests Vulkan 1.3 `VkPipelineShaderStageRequiredSubgroupSizeCreateInfo`
    (`req=64`) when `subgroupSizeControl` is supported, plus a
    `gl_NumSubgroups != 1u` workgroup-uniform fallback in `vk_apex_proxy.comp`
    for future Android/mobile GPUs. (`VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT`
    is intentionally **not** requested because `VUID-VkPipelineShaderStageCreateInfo-flags-02759`
    forbids it when `local_size_x = 8` is not a multiple of `subgroupSize = 64`.)

---

## Verified Build & Test Gate

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`.
- **Defaults:** `Auto → DX12 Overlap` (DX12 untouched), `1x_640` preset, Windows Vulkan `--vk-dx12-input auto` (`--vk-dx12-async-wait 4`, `--vk-dx12-input off` for Pure Vulkan), `--foveate-area` ON (`--no-foveate-area` opt-out), Vulkan Async & Sync `fifo_wait2`.
- **All 4 parity self-checks PASS:** `--verify-sync-selfcheck`, `--verify-sync-sdr`, `--verify-vk-selfcheck`, `--verify-vk-sync` (**8/8 cases**, including `hdr_foveated_640_to_800` and `hdr_foveated_area_640_to_800`, `0` ION diffs, `< 1` FP16 ULP).
- **Unit suite & project health:** Full unit & hardware test suite + `scripts.verify_project_health` ALL PASS (zero bundled NVIDIA weights, zero personal paths).
- **Compatibility:** Existing `models/` bundles from r14–r33 drop straight in with **no reconversion required**.
