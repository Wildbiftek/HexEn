# HexEn r31 Promotions & Go/No-Go Gate Report

> **Host:** Snapdragon X2 Elite Extreme (`X2E94100`), Adreno X2-90 Vulkan `1.4.351` (driver `32.0.187.1`), Hexagon V81 (`30.0.230.10000`, QAIRT `2.53.0.261127`), Windows 11 ARM64, `2880×1800` 120 Hz HDR, **unlocked, AC power**.

## Executive Go/No-Go Summary

| Candidate | Decision | Opt-Out / Opt-In Flag | Key Measured Result (`unlocked, AC`) |
|---|---|---|---|
| **1. `--sync-overlap`** | **GO — Promoted Default ON** | `--no-sync-overlap` | Mirrored `sync_duel` on `2x_320_384`: `+22.1%` fresh/s (`54.23/s`), `-16.6 ms` p95 age, `-17.2%` gap RMS, bit-exact 1:1 frames. `--verify-sync-selfcheck` (`worst_rms=0.000406`) & `--verify-sync-sdr` (`worst_rms=0.000240`) PASS. |
| **2. `--thermal-relative-caps`** | **GO — Promoted Default ON** | `--no-thermal-relative-caps` | Warm `85%` / Hot `65%` caps scaled to preset baseline NPU time (clamped `<= 60 / 45 Hz`), making Thermal Guard active on default `1x_640` (`39.5 / 30.2 Hz`); `0.00 ms` overhead while Cool. |
| **3. Vulkan Sync Zero-Copy ION Lift** | **NO-GO for Default ON in Sync** (wired behind opt-in flag; Async ION Lift stays Default ON) | `--vk-sync-ion-lift` (default OFF) / `--no-vk-sync-ion-lift` | Parity 100% PASS (`--verify-vk-sync`: `0` U16 diffs across HDR/SDR/Foveated `512→448`, `pack_ms` `0.459 → 0.037 ms`). However, live 60 FPS AC ABBA showed serial Adreno DCVS `map` jumped `+3.21 ms` (`2.79 → 6.00 ms` on `1x_384`) and `+3.04 ms` (`4.95 → 7.99 ms` on `1x_512`), outweighing `-0.28..0.37 ms` host pack savings (`1x_512` `47.5 → 43.8 fresh/s`, `age50 +2.5..2.8 ms`; SoC `-0.53..0.86 W`). Kept opt-in so Sync critical path stays fast. |
| **4. `--vk-adaptive-contention` (`>= 40 FPS` Tier-2 gate)** | **GO — Promoted Default ON for Vulkan** | `--no-vk-adaptive-contention` | Fixed bursty WGC FPS smoothing (harmonic `dt_ms` EWMA eliminates Jensen's-inequality bias). **Mode-8 unloaded:** `0` false triggers (`T574/0/0 P0`), `99.8%` ION lift (`436/437`). **Mode-8 heavy 100% 3D ABBA:** DispFPS `30.73 → 36.09` (`+17.4%`), Fresh/s `20.66 → 24.54` (`+18.8%`), Gap95 `93.66 → 74.22 ms` (`-19.4 ms`), Age95 `184.12 → 173.96 ms` (`-10.2 ms`), Rival `100.0%` retained (`56.27` vs `56.26`). |
| **5. `--auto-vk-sync` (`Auto + Sync → Vulkan`)** | **HOLD Default OFF** (wired + verified; awaits Live Test A) | `--auto-vk-sync` (default OFF) / `--no-auto-vk-sync` | Whitelist / cached `--verify-vk-sync` gated; cascades `Vulkan Sync → DX12 Sync → CPU Sync`. **60 FPS AC:** HDR `1x_384` `57.0 fresh/s` (`age95 16.6 ms`), Foveated `1x_512→448` `56.9 fresh/s` (`age95 18.4 ms`), SDR `1x_384` `56.9 fresh/s` (`age95 16.6 ms`); `--inject-vk-fault device_lost:1:30` cascaded cleanly (`vk=30 → dx12=499, dx11=0`, 0 freezes). |
| **6. `--vk-framewarp` (`Framewarp: Auto` parity)** | **HOLD Default OFF** (wired + bug-fixed; awaits Live Test B2) | `--vk-framewarp` (default OFF) / `--no-vk-framewarp` | Now obeys `Framewarp: Auto` panel/prefs toggle (`0` fills with `--no-framewarp`). Fixed false-overrun wall-time cooldown bug (`now_ms() - fill_submit_ms` included next-frame wait): on `< 40 W` (`20.7 W` SoC) 30 FPS HDR pan card, fills jumped `21 → 259`, `0` failures, `0` faults, effective display cadence `28.7 → 50.1 FPS` (`+74.6%`). |

## Ready-to-Run Live AC Validation Commands (Part 3, ~10 min total)

Run from the HexEn repository root on unlocked AC power with the game window open in Borderless Fullscreen (`winsound` beeps announce every phase and completion):

```powershell
# Test A (Clair Obscur, HDR Borderless — decides Auto + Sync -> Vulkan default):
.\.venv\Scripts\python.exe -m scripts.bench_r31_live_gates --only a --title "Clair Obscur" --seconds 16

# Test B1 (Clair Obscur, Async 1x_640 — verifies Tier-1 cap holds Age95 at ~28 FPS):
.\.venv\Scripts\python.exe -m scripts.bench_r31_live_gates --only b1 --title "Clair Obscur" --seconds 16

# Test B2 (30-40 FPS scene under 40 W SoC — pan slowly for eyeball check):
.\.venv\Scripts\python.exe -m scripts.bench_r31_live_gates --only b2 --title "<GameTitle>" --seconds 16

# Or run A + B1 + B2 back-to-back in one fire-and-forget sweep on Clair Obscur:
.\.venv\Scripts\python.exe -m scripts.bench_r31_live_gates --only all --title "Clair Obscur" --seconds 16

# Test C (Optional — 60 FPS game in Sync while Hot >= 48 W SoC, e.g. RE3 / Skyrim / KCD 2):
.\.venv\Scripts\python.exe -m scripts.bench_r31_live_gates --only c --title "<60FPSGame>" --c-seconds 20
```

## Live Clair Obscur AC Gate Results (`2880×1800` Borderless HDR, `unlocked, AC`)

Measured via `python -m scripts.bench_r31_live_gates --only all --title "Clair Obscur" --seconds 16 --test-vk-sync-ion`:

### Test A — Heavy-3D Sync Gate (`1x_384` + Neural History 50% ABBA & Foveated `1x_512→448`)

| Arm | Fresh/s | Age p50 / p95 | Gap p95 | QNN p50 | SoC / GPU W | Faults |
|---|---:|---:|---:|---:|---:|---:|
| **DX12 Matched Sync (`1x_384` NH50, mean 2x)** | **27.29/s** | **12.3 / 14.5 ms** | **53.5 ms** | 9.1 ms | 51.15 / 19.18 W | 0 |
| Vulkan 1.4 Matched Sync (`1x_384` NH50, mean 2x) | 25.32/s | 20.9 / 67.6 ms | 86.2 ms | 9.1 ms | 51.03 / 18.82 W | 0 |
| **DX12 Matched Sync (`1x_512→448` Foveated)** | **27.3/s** | **14.2 / 16.1 ms** | **51.8 ms** | 10.8 ms | 51.95 / 19.19 W | 0 |
| Vulkan 1.4 Matched Sync (`1x_512→448` Foveated) | 25.4/s | 21.5 / 67.6 ms | 86.3 ms | 10.8 ms | 51.82 / 18.88 W | 0 |
| Vulkan Sync `1x_384` `--no-vk-sync-ion-lift` | 26.1/s | 22.1 / 68.5 ms | 85.5 ms | 9.1 ms | 51.66 / 18.92 W | 0 |
| Vulkan Sync `1x_384` `--vk-sync-ion-lift` (418/419 ION) | 26.0/s | 20.9 / 67.6 ms | 83.9 ms | 9.1 ms | 51.40 / 18.94 W | 0 |

- **Verdict: HOLD `--auto-vk-sync` default OFF.** DX12 Matched Sync's Node-1 async compute proxy avoids Node-0 3D contention completely (`Age95 14.5 ms` vs Vulkan `67.6 ms`, `Gap95 53.5 ms` vs `86.2 ms`, `+7.8%` fresh/s). Vulkan Sync remains selectable explicitly (and via `--auto-vk-sync` for light 60 FPS scenes where Vulkan wins `57.0` vs `55.9 fresh/s` and `Age95 16.6` vs `20.2 ms`).

### Test B1 — Vulkan Tier-1 Contention Gate (`Async 1x_640` ABBA, ~27 FPS Heavy 3D)

| Arm (mean 2x ABBA) | DispFPS | Fresh/s | Age p95 | Gap p95 | Tier-2 Frames / Blocked | SoC W |
|---|---:|---:|---:|---:|---:|---:|
| Vulkan `--no-vk-adaptive-contention` | 26.41 | 22.35/s | 136.4 ms | 61.6 ms | n/a | 54.25 W |
| **Vulkan `--vk-adaptive-contention` (r31 default ON)** | **26.88 (+1.8%)** | **23.05/s (+3.1%)** | **111.9 ms (-24.5 ms)** | **51.2 ms (-10.4 ms)** | **0 / 853 blocked** | 54.69 W |

- **Verdict: PASS — confirmed default ON for Vulkan.** The `>= 40 FPS` harmonic-`dt` gate blocked all `853` Tier-2 escalations and flipped the prior `+31 ms` Age95 regression into a **`-24.5 ms` Age95 win** and **`-10.4 ms` Gap95 win**.

### Test B2 — Vulkan Framewarp PowerGate Check (`Clair Obscur`, `55.1 W` SoC)

- `--no-vk-framewarp`: `27.1 FPS`, `Age95 112.0 ms`, `Gap95 49.6 ms`, `SoC 54.76 W`, `fills=0`.
- `--vk-framewarp`: `27.0 FPS`, `Age95 111.7 ms`, `Gap95 50.5 ms`, `SoC 55.13 W`, `fills=0`, `fail=0`, `faults=0`.
- **Verdict: PowerGate safety confirmed (>45 W ceiling held fills cleanly at 0 with zero overhead).** Still needs a `< 40 W` SoC 30–40 FPS scene for live eyeball fill check before considering default ON; kept default OFF.

