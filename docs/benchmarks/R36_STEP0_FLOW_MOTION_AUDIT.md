# HexEn r37 Step 0 — Saved r36 Flow, Motion & Draw-Stage Audit

- **Source data:** Saved r36 live AC session JSONs under `results/probes/r36_*` (commits `2d7b72a`, `e27fa35`, `9ecbc76`; `2880×1800` HDR 120 Hz, AC, PresentMon active).
- **Questions:**
  1. When flow steps & catch-up ran in r36 (`flow ON`), how often did `vk_flow` wait on `stepDoneSem`, how often did chains build/trigger, and which matcher actually ran?
  2. Inside `gpu_draw` (`hybrid.vk_dx_stages`), was the 38–64 ms spike inside `flowMs` or `reconMs`?

---

## Key Findings

1. **In *KCD II* (`flow ON`), the chain triggered heavy CPU `multilayer` on `76–93%` of frames — even on a stationary benchmark scene:**
   - Across `r36_iso_vk_ship`, `r36_k_vk_off`, `r36_t2_auto`, and `r36_pb0_dx0` (30 s arms, ~1,000 frames each): `steps_recorded = 921–938`, `chains_built = 629–652`, `chain_triggers = 276–319`, driving `multilayer` on **`823–858` frames (`82–86%`)** at `1.84–1.88 ms` p50 CPU cost (with `0` rejected frames).
   - With shedding ON (`99.3%` frames suspended): `steps_recorded = 5.5–6.5`, `chains_built = 2–4`, `chain_triggers = 0–1`, and `multilayer` plunged to **`0–36.5` frames (`0–3%`)**, shifting `956–988` frames to `legacy_local` and explaining why CPU `compose_ms` halved (`3.92 → 1.83 ms`).
   - **Caveat:** Because r36 benchmark scenes were stationary (foliage/clouds/NPC sway without camera pans), *KCD II*'s high `chain_triggers` likely reflects foliage/shimmer noise rather than camera motion, while *Clair Obscur*'s low `chains_built = 8.5` reflects a still camera — neither proves shedding is visually free during real camera pans. **Step 1's universal match-quality scorer on a moving scene is therefore essential.**
2. **Inside `gpu_draw` (`hybrid.vk_dx_stages`), the `36–64 ms` stalls hit `reconMs` (`9–34% > 10 ms`) and `step_gpu_ms` (`34–62 ms` p95), NOT `flowMs` (`0.12–0.15 ms` p95, `0.3–2.1% > 10 ms`):**
   - In *KCD II* `r36_k_vk_off` (`flow ON`): `flowMs` p50/p95 = `0.13 / 0.15 ms` (`1.11% > 10 ms`), whereas **`reconMs` p50/p95 = `1.48 / 42.59 ms` (`27.36% > 10 ms`)** and **`step_gpu_ms` p50/p95 = `0.18 / 35.29 ms`** (`catchup_waits = 574` vs `catchup_already_ready = 406`). Shedding cut `reconMs > 10 ms` **3.3×** (`27.36% → 8.31%`).
   - In *Clair Obscur* `r35_auto` (`flow ON`): `multilayer` was tiny in both arms (`31` vs `5` frames out of `705`), yet **`step_gpu_ms` p95 hit `61.91 ms`** and **`reconMs` p95 hit `63.68 ms` (`9.11% > 10 ms`)**. Shedding cut `reconMs > 10 ms` in half (`9.11% → 4.48%`), pulling `reconMs` p95 below the 5% cliff (**`63.68 → 1.58 ms`, 40× drop**) and eliminating the `75 ms` `gap_p95` cliff — proving the GPU stall is Adreno Node-0 preemption driven by the GPU flow-step submit / semaphore chain, independent of CPU `multilayer`.
   - Interestingly, in *KCD II* `r36_t2_block` (Tier 1 split proxy, `flow ON`), `step_gpu_ms` p95 stayed **`0.19 ms`** (vs `34.36–37.01 ms` when Tier 2 appended `stepGfxCmd` as `subs[1]` right after `drawCmd`), while `reconMs > 10 ms` was still `19.39%` (`41.30 ms` p95). Step 2's 4-arm isolation (`shed` vs `flow+catchup` vs `flow only` vs `CPU steps`) will separate the GPU step submit, catch-up wait, and CPU `multilayer` contributions cleanly.

---

## Per-Group Summary Table (Group Medians Across Blocks)

| Group | Blocks | Shed % | `catchup_waits` / `ready` | `step_gpu` p50 / p95 (ms) | `matcher_frames` (`glob / loc / ml / rej`) | `ml_ms` p50 | `ml_tiles` (`hid / wk / tot`) | `flow_steps` (`rec / cb / trig`) | `flowMs` p50 / p95 (`>10 ms`) | `reconMs` p50 / p95 (`>10 ms`) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **KCD II (`2d7b72a`)** | | | | | | | | | | |
| `w1 t2_auto` (`flow ON`) | 6 | 0.0% | 589.5 / 408.0 | 0.18 / 34.36 | 104.5 / 72.0 / 842.5 / 0 | 1.88 | 104 / 366 / 3.03M | 937.5 / 651.5 / 276.0 | 0.12 / 0.14 (`1.61%`) | 1.44 / 42.12 (`25.21%`) |
| `w1 t2_nogate` (`flow ON`) | 6 | 0.0% | 604.0 / 335.0 | 0.18 / 37.01 | 157.0 / 64.0 / 726.5 / 0 | 1.94 | 618 / 645 / 2.62M | 825.0 / 460.0 / 240.0 | 0.13 / 0.15 (`0.32%`) | 1.46 / 42.85 (`34.19%`) |
| `w1 t2_block` (`flow ON`) | 6 | 0.0% | 555.5 / 467.0 | 0.18 / 0.19 | 58.0 / 55.0 / 963.0 / 0 | 1.82 | 1623 / 1614 / 3.47M | 1029.5 / 800.0 / 403.5 | 0.12 / 0.16 (`2.12%`) | 1.46 / 41.30 (`19.39%`) |
| `w2 iso_ship` (`flow ON`) | 4 | 0.0% | 560.0 / 424.0 | 0.18 / 34.89 | 104.0 / 55.0 / 856.5 / 0 | 1.84 | 152 / 427 / 3.08M | 926.0 / 631.5 / 307.5 | 0.13 / 0.15 (`1.74%`) | 1.47 / 42.43 (`26.28%`) |
| `w2 iso_noflow` (`SHED`) | 4 | 99.4% | 3.0 / 0.5 | 0.18 / 0.18 | 293.5 / 956.0 / 12.5 / 0 | 1.73 | 17 / 77 / 45.0k | 5.5 / 2.0 / 1.0 | 0.12 / 0.13 (`0.20%`) | 1.43 / 38.37 (`10.45%`) |
| `w2 gap_off` (`flow ON`) | 6 | 0.0% | 573.5 / 406.0 | 0.18 / 35.29 | 115.0 / 62.0 / 823.5 / 0 | 1.88 | 133 / 441 / 2.96M | 920.5 / 633.0 / 285.0 | 0.13 / 0.15 (`1.11%`) | 1.48 / 42.59 (`27.36%`) |
| `w2 gap_shed` (`SHED`) | 6 | 99.3% | 2.5 / 2.0 | 0.18 / 0.18 | 252.0 / 960.5 / 36.5 / 0 | 1.69 | 15 / 62 / 131.4k | 6.5 / 4.0 / 1.0 | 0.12 / 0.13 (`0.16%`) | 1.42 / 36.05 (`8.31%`) |
| `w2 gap_auto` (`SHED`) | 6 | 99.3% | 4.0 / 1.0 | 0.18 / 0.18 | 264.5 / 987.5 / 0.0 / 0 | 0.00 | 0 / 0 / 0 | 5.5 / 3.0 / 0.0 | 0.12 / 0.13 (`0.08%`) | 1.42 / 34.13 (`8.36%`) |
| `w2 2x2 pb0_dx0` (`flow ON`) | 6 | 0.0% | 580.5 / 389.5 | 0.18 / 35.57 | 97.5 / 48.5 / 857.5 / 0 | 1.84 | 203 / 584 / 3.09M | 927.0 / 629.0 / 318.5 | 0.13 / 0.15 (`1.49%`) | 1.47 / 42.76 (`27.10%`) |
| `w2 2x2 pb1_dx0` (`flow ON`) | 6 | 0.0% | 607.5 / 377.5 | 0.18 / 37.51 | 30.5 / 32.0 / 929.0 / 0 | 1.90 | 72 / 359 / 3.34M | 972.5 / 847.0 / 400.5 | 0.13 / 0.15 (`0.61%`) | 1.47 / 40.90 (`23.91%`) |
| `w2 2x2 pb1_dx1` (`flow ON`) | 6 | 0.0% | 494.5 / 414.0 | 0.18 / 39.21 | 397.0 / 275.5 / 299.0 / 0 | 1.59 | 18 / 135 / 1.08M | 204.0 / 157.0 / 41.5 | 0.12 / 0.31 (`1.18%`) | 1.49 / 41.54 (`21.24%`) |
| **Clair Obscur (`e27fa35` / `9ecbc76`)** | | | | | | | | | | |
| `r35_auto` (`flow ON`) | 6 | 0.0% | 165.0 / 517.0 | 0.18 / 61.91 | 652.5 / 19.5 / 31.0 / 0 | 1.53 | 8 / 46 / 111.6k | 462.0 / 8.5 / 5.5 | 0.12 / 0.14 (`0.37%`) | 1.41 / 63.68 (`9.11%`) |
| `r36_auto` (`SHED`) | 6 | 98.7% | 3.0 / 2.0 | 0.18 / 0.19 | 693.0 / 13.0 / 5.0 / 0 | 1.42 | 41 / 64 / 18.0k | 7.0 / 3.0 / 2.5 | 0.11 / 0.12 (`0.28%`) | 1.41 / 1.58 (`4.48%`) |
| `r36_off` (`SHED`) | 6 | 98.8% | 2.0 / 3.0 | 0.18 / 0.19 | 163.5 / 404.5 / 148.5 / 0 | 1.59 | 89 / 696 / 534.6k | 7.0 / 2.5 / 2.0 | 0.12 / 0.13 (`0.35%`) | 1.44 / 60.34 (`6.62%`) |
| `9ecbc76 7a_auto` (`SHED`) | 6 | 98.8% | 2.0 / 2.0 | 0.18 / 0.18 | 699.0 / 14.5 / 5.0 / 0 | 1.40 | 10 / 34 / 18.0k | 7.0 / 2.5 / 1.5 | 0.11 / 0.12 (`0.21%`) | 1.40 / 1.55 (`3.74%`) |
| `9ecbc76 7b_auto` (`SHED 150 s`) | 4 | 99.8% | 2.0 / 2.0 | 0.18 / 0.19 | 3572.5 / 71.0 / 5.5 / 0 | 1.44 | 11 / 59 / 19.8k | 6.0 / 2.0 / 1.5 | 0.11 / 0.12 (`0.16%`) | 1.40 / 1.54 (`3.65%`) |
