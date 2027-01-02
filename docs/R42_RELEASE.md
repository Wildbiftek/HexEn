# HexEn r42 · Speed Trap

[Download r42 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270101-r42) · [Keep r41 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270101-r41)

```text
  // HEXEN GRAND PRIX R42 · SPEED TRAP   [FROZEN ab62804 | 84/84 LIVE AC ARMS VALID | 0 FAULTS]
  ─────────────────────────────────────────────────────────────────────────────────────────────
   SPEED TRAP [HYP B ] ████████████  drawDoneSem 0.10-0.14ms | WSI TAX +8.6ms KCD2 / +3.6ms UE5
   PURE VK    [UE5   ] ████████████  FOV FRESH 13.1 -> 20.97/s (+5.95/s) | BEATS UNI ON FPS/J
   VS DX12    [UE5   ] ████████████  7/7 PRIMARY IMPROVED (+1.30 FPS | -29.0/-30.8ms cAge | -0.02J)
   DX12 8x8   [UE5   ] ████████████  3/3 PICTURE IMPROVED (-3.95pp MOV | -0.06pp STL) | 0 REG
   IDLE GATE  [FULL  ] ████████████  808/808 REPO TESTS | 10/10 HW SUITES | 6/6 VERIFY PASS
  ─────────────────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (8x8 ON) | Vulkan: Late Apex ON + Pure-VK lead fix + r43 bypass blueprint
   New opt-in diagnostics: --vk-draw-complete-watch | vk_c2s_breakdown | vk_minimal_present_probe
```

**r41 taught Vulkan to brake late for the apex. r42 sets radar speed traps at every sector of the track — catching Qualcomm's Windows `vkQueuePresentKHR` WSI tax red-handed past the finish line, unlocking Pure Vulkan's foveated throughput for Android/Linux, and locking in DX12 `8×8` flow across both engines.**

Why was Vulkan 1.4 Apex sweeping **7/7 primary metrics** against DX12 Overlap in Unreal Engine 5 (*Clair Obscur: Expedition 33*) while still trailing DX12 by `13–16 ms` at the `cAge95` and `gap99` tails in CryEngine (*Kingdom Come: Deliverance II*)? In **r42 · Speed Trap**, we stopped guessing and instrumented **every single handoff from WGC capture to photon scanout** across **84 live AC arms (`84/84 VALID`, `0` faults, `0` backoffs)** plus a zero-shader minimal Vulkan-vs-DX12 clear+present probe (`13` offline + `8` live cases):

1. **Speed Trap Forensics — Hypothesis B Proven Across Offline & Both Live Games (`241a1e8`, `1054768`):**
   - Added opt-in `--vk-draw-complete-watch` (dedicated `drawObsThread` watching `drawDoneSem`, never polled at slot reuse), pre/post-`scPre` `acquire_wait_gpu_ms` GPU timestamps, 3-way PresentMon join with `> 10 ms` shares in `scripts/display_confirm.py`, and standalone `tests/vk_minimal_present_probe.cpp` (0-shader Vulkan 1.4 vs DX12 Flip-Model clear+present).
   - **Hypothesis A (hidden tile/resolve draw work) & `acquireSem` inflation — RULED OUT:** Our Vulkan draw finishes and signals `drawDoneSem` within **`0.10–0.14 ms` (`0.0–0.1% > 10 ms`)** of its GPU end timestamp, and `acquire_wait_gpu_ms` is **`0.00 ms` (`0.0% > 10 ms`)** in both games.
   - **Hypothesis B (`vkQueuePresentKHR` WSI graphics-queue work) — PROVEN:** Between `drawDoneSem` completion and PresentMon's GPU-complete stamp, Qualcomm's Windows Vulkan WSI (`32.0.187.1`) adds **`+8.60–8.76 ms` mean (`p95 37.8–39.0 ms`, `20.7–22.7% > 10 ms`)** in *KCD II* and **`+3.62–3.67 ms` (`p95 16.1–23.2 ms`, `5.5–7.5% > 10 ms`)** in *Clair Obscur* — vs DX12 Overlap's **`0.23–0.40 ms` (`0.0–0.1% > 10 ms`)**.
   - **Reproduced with zero shaders (`vk_minimal_present_probe`):** Even a bare clear+present program loses **`+5.08 / +3.48 ms`** offline under 3D contention (unchanged at `+3.02–3.82 ms` across `--no-comp`, `--no-pid`, `--images 2/4`, `--sdr`, `--high-prio`, `--acquire-top`), **`+3.32 ms` (`6.5% > 10 ms`)** live next to *KCD II*, and **`+1.38 ms` (`3.3% > 10 ms`)** live next to *Clair Obscur* — vs DX12's **`-0.07 to +0.50 ms` (`0.0% > 10 ms`)**.
   - **Next-release blueprint delivered (not built in r42):** Corrected the r40 median-only root-cause notes and authored [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md) detailing zero-copy `VK_KHR_external_memory_win32` presentation through Windows 11's `IPresentationManager` (`SHARED_DISPLAYABLE` Independent Flip proven in `R13_DISPLAY_LAB.md`) / opaque DXGI Flip-Model to eliminate the Windows WSI tax while keeping Android/Linux 100% native `VkSwapchainKHR`.

2. **Pure Vulkan *Clair Obscur* Foveated Inversion Fixed (`6748cb8` — Android/Linux Path):**
   - Diagnosed r40's Pure Vulkan (`--vk-dx12-input off`) anomaly where faster `1x_512` foveated dropped to `13.1/s` behind `1x_640` uniform's `17.5/s`: back-to-back graphics-queue proxy bursts (`~1.5 ms` apart) let `2 × 14.5 ms` `1x_512` inferences overwrite unconsumed `ready_effect` inside a single `41.7 ms` frame.
   - Calibrating `LateApexPolicy`'s Pure Vulkan proxy lead (`last_proxy_service_ms()` when `!dx12_input_active()`, plus non-blocking `obsThread` burst coalescing) lifted Pure Vulkan `1x_512` foveated from **`13.1/s` (r40) / `15.03/s` (`--no-vk-late-apex`) → `20.97/s` (`+5.95/s [+3.22, +8.67]` IMPROVED!)**, cutting `cAge50/95` (`89.1/159.4 → 84.4/149.9 ms`) and beating Pure Vulkan Uniform on **`game_fps` (`+0.30`)**, **`age_p95` (`-15.5 ms`)**, **`gap_p99` (`-6.7 ms`)**, and **`J/disp` (`-0.097 J`)** *(disclosed trade vs `--no-vk-late-apex`: `gap_p95 +5.14 ms` and pickup-to-screen picture delay **`+11.60 ms [+9.93, +13.27]`** because Pure Vulkan absorbed only ~20% of the wait; see r43 Step 1c re-score in [R42_VALIDATION_AND_FINDINGS.md](R42_VALIDATION_AND_FINDINGS.md#51-r43-step-1c-picture-delay-re-score-starts-at-pickup-t_frame0))*.

3. **9-Stage `capture → submit` Breakdown, Honest Step 4 Overlap Rejection & *KCD II* FPS Closure (`f5249bd`, `ff4a52d`, `ab62804`):**
   - Added zero-sort O(1) 9-stage `vk_c2s_breakdown` telemetry exposing serial `dx12_wait` (`2.64–3.01 ms`) before `select_wait` (`2.40–5.29 ms`).
   - Built and live A/B-tested `select()`-before-`dx12_wait` overlap (`--vk-overlap-select-dx12`) in both games: it collapsed `dx12_wait` (`2.64→0.03 ms` / `3.01→0.87 ms`) and cut glass-to-glass `capture → on_screen` p50 (`-3.33 / -1.43 ms`), **but failed our strict pass gate** (*KCD II* Fov `age_p95 +3.71 ms [+1.62, +5.81]` REGRESSED; *Clair* Uni `gap_p99 +2.77 ms [+0.94, +4.60]` & `long_gap +0.47 pp` REGRESSED by crowding `LateApex`'s 28 ms cap) → **reverted default to OFF in `ab62804`** (opt-in `--vk-overlap-select-dx12` retained).
   - Meanwhile, shipped Vulkan (`ab62804`) **already leads DX12 Overlap on game FPS across all 4 modes** (*KCD II* Uni `+0.27`, *KCD II* Fov `+1.03`, *Clair* Uni `+1.05`, *Clair* Fov `+1.30` with **7/7 PRIMARY IMPROVED**!), eliminating r40's `-2.99 FPS` *KCD II* Uniform deficit.

4. **DX12 `8×8` Repeat Gate Confirmed & DX12 Graphics-Lane Audit (DX12 Behavior Untouched):**
   - **Step 5b (*Clair Obscur* `var_speed`, `--eval-motion-match 8`):** **`PICTURE GATE: PASS (3/3 IMPROVED)`** — `bad_all 11.05 → 8.64% (-2.41 pp)`, `bad_moving 17.72 → 13.77% (-3.95 pp)`, `bad_still 0.130 → 0.068% (-0.062 pp)`, `6/7` speed/delay/power PASS, `0` regressions, and r40's `+1.5 pp` `long_gap` concern vanished (`+0.11 pp`, flat); `cAge95 -0.03 ms [-10.38, +10.32]` `INCONCLUSIVE`. **`--dx12-flow-8x8` remains ON by default.**
   - **Step 5c note (no DX12 code changed):** Confirmed `native/dx12_hybrid.hpp:2403–2449` passes `catchup_steps = 0` (`step_draws = 0`) on the light-load graphics lane, running the 81-candidate unguided `8×8` search at `0.207–0.416 ms` (`640×360`, `~2.1×`) / `0.153–0.163 ms` (`512×288`, `~3.2×`) on Adreno X2-90 — logged for future DX12 tuning. *(Step 5d true non-GPU-bound 60+ FPS real game deferred; synthetic 24/60/120 FPS verified on idle GPU.)*

---

## Live AC Scoreboard (`ab62804` ≡ `ff4a52d ser`, `2880×1800` HDR 120 Hz, AC, PresentMon — `84/84 VALID`)

Full per-arm breakdowns, paired 95% CIs, Step 1b offline/live probe tables, Step 4 Overlap A/B tables, and every `REGRESSED` / `INCONCLUSIVE` disclosure live in [R42_VALIDATION_AND_FINDINGS.md](R42_VALIDATION_AND_FINDINGS.md) and sanitized committed JSONs ([r42_clair_summary.json](benchmarks/r42_clair_summary.json), [r42_kcd2_summary.json](benchmarks/r42_kcd2_summary.json), [r42_step1b_offline_summary.json](benchmarks/r42_step1b_offline_summary.json)).

| Game & Mode (`4×30 s` mirrored) | Path | Game FPS | Disp FPS | Fresh/s | `cAge50 / cAge95` | `gap95 / gap99` | `host→PM GPU` (`>10 ms`) | J / disp | Paired Gate |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| ***Clair Obscur*** `1x_512` Fov | **Vulkan (r42)** | **`25.43`** | **`26.19`** | **`24.93`** | **`42.8 / 86.5 ms`** | **`47.2 / 54.9 ms`** | `+3.62 ms` (`7.5%`) | **`1.718`** | **`7/7 PRIMARY IMPROVED` vs DX12** |
| ***Clair Obscur*** `1x_512` Fov | DX12 Overlap | `24.14` | `25.94` | `23.80` | `71.8 / 117.4 ms` | `48.7 / 56.0 ms` | `0.23 ms*` (`0.0%`) | `1.739` | — |
| ***Clair Obscur*** `1x_640` Uni | **Vulkan (r42)** | **`25.17`** | `25.85` | **`24.40`** | **`45.8 / 111.3 ms`** | `48.7 / 60.4 ms` | `+3.67 ms` (`5.5%`) | **`1.791`** | `6/7 PASS` (`age95` INCONC) |
| ***Clair Obscur*** `1x_640` Uni | DX12 Overlap | `24.12` | `25.98` | `23.02` | `73.7 / 117.7 ms` | `48.2 / 56.7 ms` | `0.25 ms*` (`0.1%`) | `1.799` | — |
| ***Clair Obscur*** Pure VK (`off`) | `1x_512` `nola` → **shipped** | `25.42 → 25.37` | `26.01 → 26.00` | **`15.03 → 20.97`** | **`89.1/159.4 → 84.4/149.9`** | `46.8 → 51.9 ms` | `+4.42 ms` (`7.3%`) | `1.719` | **`fresh +5.95/s` IMPROVED** (`gap95 +5.14` trade) |
| ***Clair Obscur*** DX12 MME | `16×16` → **`8×8`** | `24.67 → 24.69` | `26.54 → 26.39` | `22.30 → 22.44` | `72.5/120.9 → 73.7/120.8` | `48.9 → 49.3 ms` | `0.23 ms*` (`0.0%`) | `1.802` | **3/3 Picture IMPROVED**, `6/7` speed (`0` reg) |
| ***KCD II*** `1x_512` Fov | Vulkan (r42) | **`45.48`** | `44.90` | **`34.97`** | `67.8 / 119.7 ms` | `39.4 / 58.4 ms` | **`+8.60 ms` (`22.7%`)** | `1.107` | `gFPS +1.03`; tail = Hyp B WSI tax |
| ***KCD II*** `1x_512` Fov | DX12 Overlap | `44.45` | `45.68` | `34.79` | **`66.7 / 104.1 ms`** | **`36.2 / 42.6 ms`** | `0.30 ms*` (`0.0%`) | `1.094` | — |
| ***KCD II*** `1x_640` Uni | Vulkan (r42) | **`43.75`** | `43.24` | `33.60` | `83.8 / 130.1 ms` | `40.6 / 59.3 ms` | **`+8.76 ms` (`20.7%`)** | `1.220` | `gFPS +0.27` (r40 `-2.99` gone); tail = Hyp B |
| ***KCD II*** `1x_640` Uni | DX12 Overlap | `43.48` | `44.36` | `34.28` | **`81.3 / 117.5 ms`** | **`39.7 / 43.0 ms`** | `0.40 ms*` (`0.0%`) | `1.213` | — |

*\*DX12 column shows `gpu_end → PM GPU complete`.*

---

## Verified Build & Idle-GPU Test Gate (`ab62804` + test-only `573acd8`)

- **Binaries:** Prebuilt MIT ARM64 `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, and `bin/teacher_v35_unified_bench.exe`, plus standalone `HexEn-FrameGen.cmd`.
- **Shipping Defaults (unchanged from r41; every opt-in diagnostic stays OFF by default):**
  - `Auto → DX12 Overlap` (`--dx12-flow-8x8` ON, `--dx12-early-pickup` ON, `--dx12-inline-gpu-step` ON, `--dx12-foveate-area` ON, `--dx12-discard` OFF), `1x_640` preset.
  - **Vulkan 1.4 Apex:** `--vk-late-apex deferred` **ON** (now with Pure Vulkan `last_proxy_service_ms()` proxy-lead calibration & burst coalescing), `--vk-flow-8x8` **ON**, `--vk-inline-gpu-step` **ON**, `--vk-dx12-input auto` (separable proxy + `6 ms` wait; `--vk-dx12-input off` for Pure Vulkan / Android / Linux), `--vk-pace-before-capture auto`, `--foveate-area` **ON**, `fifo_wait2`; opt-in diagnostics `--vk-draw-complete-watch` OFF, `--vk-overlap-select-dx12` OFF, `--vk-draw-pace` OFF, `--late-apex-shadow` OFF.
- **Tested QAIRT SDK:** `2.53.0.261127` (Hexagon V81 `30.0.230.10000`, Adreno X2-90 `32.0.187.1`, Vulkan `1.4.351`).
- **Idle-GPU Gate (`ab62804`):** **`808/808`** full repo `unittest` PASS (`skipped=17`, `0` failures), **`10/10`** freshly compiled standalone C++/Adreno hardware suites PASS (including Case 7 Step 4 overlap check), **`6/6`** `--verify-*` overlay parity checks PASS (including `--verify-async-zerocopy`), and `scripts/verify_project_health.py` **ALL PASS**.
- **Compatibility:** Existing `models/` bundles from r14–r41 drop straight in with **no reconversion required**.
