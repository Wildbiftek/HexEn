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
