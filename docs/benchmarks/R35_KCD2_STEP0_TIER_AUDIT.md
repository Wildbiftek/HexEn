# HexEn r36 Step 0 — Saved r35 *KCD II* Vulkan Tier-Share Audit

- **Source data:** Saved r35 live AC session logs (`r35_live_ac_kcd2`, commit `e56fb43`, 2880×1800 HDR 120 Hz, AC).
- **Question:** Does *KCD II*'s game FPS follow Tier 2 (`single-submit`) share within a session — i.e., was the 42 FPS Tier 2 gate starving *KCD II* out of a faster Tier 2?

## Finding

**No — the correlation is inverted.** Within the same *KCD II* session:
- Across `r35_7a` Pure Vulkan (`r35_a_vk_off`, 6×30 s): Tier 2 share vs game FPS Pearson `r = -0.71`. The two slowest blocks (`b1: 32.96 FPS`, `b6: 32.81 FPS`) had the **highest** Tier 2 shares (`50.7%`, `52.4%`), while faster blocks (`b3: 34.03 FPS`, `b4: 34.53 FPS`) had lower Tier 2 shares (`32.9%`, `36.8%`).
- Across `r35_7d` (`pace_before` OFF vs ON, 12×30 s): Tier 2 share vs game FPS Pearson `r = -0.79`. `pb_on` ran faster (**35.06 vs 32.46 FPS**, peaking at `36.90 FPS` on `b2`) with **lower** Tier 2 share (**median `30.6%`**, `b2: 21.9%`) than `pb_off` (median `46.8%`).
- Across all 26 non-forced-DX12 Async Vulkan arms (`r35_a_vk_off`, `r35_al_*`, `r35_pb_*`): Tier 2 share vs game FPS `r = -0.72`, and Tier 2 share vs `wait > 5 ms` share `r = +0.67` (more Tier 2 coincides with *more* WSI wait backpressure and *lower* game FPS).
- **Implication for Step 3:** *KCD II* was already entering Tier 2 on `31–52%` of frames due to bursty WGC intervals; blocking Tier 2 (`--vk-tier2-gate block`) may actually *improve* *KCD II* FPS compared to `auto` or `nogate`, so Step 3's `auto` vs `nogate` vs `block` comparison is directly diagnostic.

## Per-Arm Table (All Saved r35 *KCD II* Vulkan Arms)

| Phase | Arm | Preset | Game FPS | fresh/s | age p95 (ms) | T0 % | T1 % | T2 % | T2 blocked | Single-submit % | wait > 5 ms % |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| `r35_7a_async_640` | `r35_a_vk_off_b1` | `1x_640` | 32.96 | 23.88 | 170.1 | 0.7% | 48.6% | 50.7% | 360 | 50.6% | 47.1% |
| `r35_7a_async_640` | `r35_a_vk_on_b1` | `1x_640` | 31.88 | 22.49 | 125.9 | 0.5% | 58.9% | 40.6% | 513 | 9.6% | 51.4% |
| `r35_7a_async_640` | `r35_a_vk_on_b2` | `1x_640` | 31.10 | 22.19 | 125.7 | 0.5% | 57.4% | 42.0% | 491 | 9.7% | 51.8% |
| `r35_7a_async_640` | `r35_a_vk_off_b2` | `1x_640` | 33.50 | 23.92 | 168.4 | 0.7% | 67.9% | 31.4% | 552 | 31.3% | 42.4% |
| `r35_7a_async_640` | `r35_a_vk_on_b3` | `1x_640` | 30.90 | 21.60 | 127.4 | 0.5% | 81.9% | 17.5% | 728 | 9.6% | 56.1% |
| `r35_7a_async_640` | `r35_a_vk_off_b3` | `1x_640` | 34.03 | 23.85 | 168.8 | 0.5% | 66.6% | 32.9% | 464 | 32.8% | 39.9% |
| `r35_7a_async_640` | `r35_a_vk_off_b4` | `1x_640` | 34.53 | 24.98 | 168.9 | 0.9% | 62.3% | 36.8% | 442 | 36.7% | 41.3% |
| `r35_7a_async_640` | `r35_a_vk_on_b4` | `1x_640` | 31.28 | 22.77 | 126.8 | 0.6% | 62.1% | 37.2% | 515 | 9.8% | 51.8% |
| `r35_7a_async_640` | `r35_a_vk_off_b5` | `1x_640` | 33.14 | 23.33 | 169.1 | 0.5% | 59.5% | 40.0% | 457 | 39.9% | 45.1% |
| `r35_7a_async_640` | `r35_a_vk_on_b5` | `1x_640` | 31.99 | 22.83 | 126.1 | 0.5% | 77.9% | 21.6% | 682 | 9.7% | 49.3% |
| `r35_7a_async_640` | `r35_a_vk_on_b6` | `1x_640` | 32.25 | 23.53 | 126.4 | 0.5% | 82.3% | 17.1% | 723 | 9.2% | 49.1% |
| `r35_7a_async_640` | `r35_a_vk_off_b6` | `1x_640` | 32.81 | 23.54 | 168.8 | 2.0% | 45.6% | 52.4% | 319 | 52.2% | 47.9% |
| `r35_7b_auto_long_640` | `r35_al_vk_off_b1` | `1x_640` | 34.72 | 24.90 | 168.7 | 0.6% | 61.3% | 38.1% | 2240 | 38.0% | 42.0% |
| `r35_7b_auto_long_640` | `r35_al_vk_auto_b1` | `1x_640` | 33.88 | 24.19 | 168.2 | 0.1% | 61.6% | 38.3% | 2373 | 38.4% | 43.8% |
| `r35_7b_auto_long_640` | `r35_al_vk_auto_b2` | `1x_640` | 34.44 | 24.65 | 167.6 | 0.2% | 63.4% | 36.4% | 2356 | 36.6% | 42.1% |
| `r35_7b_auto_long_640` | `r35_al_vk_off_b2` | `1x_640` | 34.01 | 23.93 | 166.9 | 0.1% | 65.3% | 34.6% | 2648 | 34.5% | 43.6% |
| `r35_7b_auto_long_640` | `r35_al_vk_off_b3` | `1x_640` | 34.13 | 24.49 | 168.3 | 0.4% | 56.6% | 43.0% | 2026 | 42.9% | 44.0% |
| `r35_7b_auto_long_640` | `r35_al_vk_auto_b3` | `1x_640` | 34.05 | 24.15 | 168.0 | 0.1% | 67.0% | 32.9% | 2612 | 33.1% | 44.0% |
| `r35_7b_auto_long_640` | `r35_al_vk_auto_b4` | `1x_640` | 34.36 | 24.83 | 168.4 | 0.1% | 57.8% | 42.1% | 2156 | 42.2% | 42.5% |
| `r35_7b_auto_long_640` | `r35_al_vk_off_b4` | `1x_640` | 34.10 | 24.32 | 168.0 | 0.2% | 62.1% | 37.7% | 2384 | 37.7% | 43.2% |
| `r35_7c_sync_384` | `r35_s_vk_off_b1` | `1x_384` | 42.53 | 33.83 | 42.9 | 0.0% | 0.0% | 0.0% | 0 | 0.0% | 0.2% |
| `r35_7c_sync_384` | `r35_s_vk_auto_b1` | `1x_384` | 40.06 | 39.96 | 37.4 | 0.4% | 0.0% | 99.6% | 0 | 0.0% | 5.7% |
| `r35_7c_sync_384` | `r35_s_vk_auto_b2` | `1x_384` | 39.95 | 39.92 | 37.0 | 0.5% | 2.7% | 96.8% | 0 | 0.0% | 6.5% |
| `r35_7c_sync_384` | `r35_s_vk_off_b2` | `1x_384` | 43.14 | 32.98 | 43.3 | 0.0% | 0.0% | 0.0% | 0 | 0.0% | 0.3% |
| `r35_7c_sync_384` | `r35_s_vk_auto_b3` | `1x_384` | 40.12 | 39.88 | 42.6 | 0.4% | 3.6% | 96.0% | 0 | 0.0% | 7.5% |
| `r35_7c_sync_384` | `r35_s_vk_off_b3` | `1x_384` | 43.81 | 32.09 | 42.3 | 0.0% | 0.0% | 0.0% | 0 | 0.0% | 0.1% |
| `r35_7c_sync_384` | `r35_s_vk_off_b4` | `1x_384` | 43.74 | 33.18 | 43.2 | 0.0% | 0.0% | 0.0% | 0 | 0.0% | 0.1% |
| `r35_7c_sync_384` | `r35_s_vk_auto_b4` | `1x_384` | 40.38 | 40.21 | 38.4 | 0.4% | 0.0% | 99.6% | 0 | 0.0% | 7.2% |
| `r35_7c_sync_384` | `r35_s_vk_off_b5` | `1x_384` | 42.92 | 34.16 | 42.2 | 0.0% | 0.0% | 0.0% | 0 | 0.0% | 0.1% |
| `r35_7c_sync_384` | `r35_s_vk_auto_b5` | `1x_384` | 39.74 | 39.41 | 43.0 | 0.5% | 0.0% | 99.5% | 0 | 0.0% | 9.1% |
| `r35_7c_sync_384` | `r35_s_vk_auto_b6` | `1x_384` | 40.03 | 39.83 | 42.6 | 0.4% | 0.0% | 99.6% | 0 | 0.0% | 6.8% |
| `r35_7c_sync_384` | `r35_s_vk_off_b6` | `1x_384` | 40.68 | 31.79 | 46.0 | 0.0% | 0.0% | 0.0% | 0 | 0.0% | 1.5% |
| `r35_7d_pace_before_640` | `r35_pb_off_b1` | `1x_640` | 32.27 | 23.68 | 169.0 | 0.5% | 50.7% | 48.8% | 337 | 49.2% | 48.2% |
| `r35_7d_pace_before_640` | `r35_pb_on_b1` | `1x_640` | 34.70 | 25.24 | 133.6 | 0.5% | 58.1% | 41.4% | 430 | 41.7% | 44.6% |
| `r35_7d_pace_before_640` | `r35_pb_on_b2` | `1x_640` | 36.90 | 26.13 | 128.1 | 1.3% | 76.8% | 21.9% | 617 | 22.7% | 38.5% |
| `r35_7d_pace_before_640` | `r35_pb_off_b2` | `1x_640` | 31.70 | 22.56 | 170.7 | 0.7% | 48.8% | 50.4% | 384 | 50.6% | 49.3% |
| `r35_7d_pace_before_640` | `r35_pb_off_b3` | `1x_640` | 32.25 | 23.10 | 170.1 | 0.7% | 48.3% | 51.0% | 389 | 51.1% | 51.7% |
| `r35_7d_pace_before_640` | `r35_pb_on_b3` | `1x_640` | 34.85 | 25.05 | 132.4 | 0.5% | 71.3% | 28.2% | 522 | 29.0% | 42.7% |
| `r35_7d_pace_before_640` | `r35_pb_on_b4` | `1x_640` | 34.76 | 24.83 | 132.3 | 0.5% | 68.8% | 30.7% | 540 | 31.0% | 47.5% |
| `r35_7d_pace_before_640` | `r35_pb_off_b4` | `1x_640` | 32.81 | 23.13 | 170.7 | 1.5% | 62.2% | 36.3% | 462 | 36.8% | 45.2% |
| `r35_7d_pace_before_640` | `r35_pb_off_b5` | `1x_640` | 33.60 | 23.34 | 169.4 | 0.7% | 58.7% | 40.6% | 480 | 40.9% | 45.8% |
| `r35_7d_pace_before_640` | `r35_pb_on_b5` | `1x_640` | 35.27 | 24.83 | 132.9 | 0.5% | 69.0% | 30.5% | 519 | 31.0% | 44.4% |
| `r35_7d_pace_before_640` | `r35_pb_on_b6` | `1x_640` | 35.44 | 25.58 | 132.8 | 0.8% | 54.0% | 45.2% | 405 | 45.5% | 40.3% |
| `r35_7d_pace_before_640` | `r35_pb_off_b6` | `1x_640` | 32.65 | 23.28 | 168.6 | 0.5% | 54.7% | 44.8% | 427 | 44.9% | 46.2% |
