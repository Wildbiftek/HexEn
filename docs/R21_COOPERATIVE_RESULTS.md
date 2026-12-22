# Optional DX12 cooperation · synthetic game trials

**Keep the player default Off pending game validation.** Try Local for player-only timing. Try Align with the [optional x64 add-on](COOPERATIVE_ADDON.md) when a renderer already has several submissions per frame. The initial pacing-only trial improved latency but lost throughput. The [completion timing trial](#completion-timing) recovered that throughput.

## Setup

The test ran ReShade 6.9.1 with full add-on support inside an x64 DX12 producer on the Snapdragon X2 Elite Extreme, Adreno X2-90, Windows ARM64. A separate ARM64 lab player used DX12 Overlap, Window WGC, Local Motion and B 320 → 384 with a 2880 × 1800 HDR window on a 120 Hz display. No game installation was modified. This fixture draws 32 moving HDR strips using eight existing submissions per frame and 320 shader iterations. It does not link the producer SDK. Unlike the [independent pressure experiment](R17_COOPERATIVE.md#separate-the-submission-count-from-the-in-flight-limit), the application submitting the load is also the captured application.

The original short waits hit their budget on 2,966 of 2,967 attempts in the heavy fixed-limit screen. The revised add-on uses a high-resolution waitable timer scoped to its queue and caps total requested waits per frame. Adaptive uses a bounded prior-frame interval to choose the budget, ignores very sparse schedules and samples every second submission in long sequences. The limiter requests two outstanding groups. An expired budget lets the renderer continue, so this is a soft limit.

## Mirrored comparison

Two 14-second passes per setting, reversing order. The Off control had the add-on loaded and disarmed. All six display traces passed the ordered Mode 8 check without flagged calls. The game-side rate counts the synthetic renderer's Present calls. Timing and energy use a common trimmed interval. Whole-session add-on counters also cover startup and shutdown.

| Policy | Producer/s | Fresh displayed/s | Age p95 ms, forward / reverse | Display gap p95 ms, forward / reverse | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| Off | 51.44 | 34.64 | 90.35 / 81.83 | 41.68 / 41.69 | 44.37 | 1.281 |
| Limit | 50.64 | 33.17 | 56.95 / 56.76 | 33.33 / 33.34 | 45.07 | 1.359 |
| Adaptive | 50.63 | 33.11 | 56.65 / 56.66 | 33.33 / 33.34 | 45.49 | 1.374 |

For Adaptive, the mean display stage fell from 24.07 / 23.10 ms to 11.63 / 12.52 ms. The network stage remained near 16.3–16.5 ms. Both policies covered 100% of measured display time with an accepted correction. Neither changes the game's shaders or the enhancement algorithm. Pixel equivalence and end-to-end input latency were not measured in this experiment.

The two Limit runs expired 188 of 12,412 waits. Adaptive expired 83 of 12,461. No queue faults were reported. A budget expiry means the CPU stopped waiting, independent of whether a frame reached the display. Neither result guarantees behavior in a commercial title. A useful trial for a permitted game is Observe first, then Limit if the renderer submits several times per frame. Switch back to Off if the small throughput tradeoff is visible or power is the priority.

Reproduce with the [build and benchmark instructions](COOPERATIVE_ADDON.md#build-from-source). The generated report uses local counters and contains no images.

## Completion timing

The first Adaptive trace had 159 repeated corrections followed by a single publication advance. In 121 cases that publication arrived within 2 ms of selection. Holding the last correction for another full frame wastes much more time than a brief sleep. Align estimates the remaining time from pickup through CPU decode and sizes the sleep using recent producer submission intervals. Local uses the display loop's cadence alone. Both release the worker mutex while waiting. A first prototype also skipped the wait under a thermal cap, losing the benefit after warm-up. The revised player still caps admission but can pick up an already admitted job.

Same workload as above, two 14 s runs per policy with the order reversed. All eight traces passed the ordered Mode 8 display checks with zero flagged calls and 100% enhanced time. Off kept ReShade loaded. Power includes the renderer. Age starts at capture and ends at the display event for a fresh correction.

| Policy | Producer/s | Fresh/s | Age p95 ms, forward / reverse | Display gap p95 ms | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| Off | 51.51 | 34.96 | 81.25 / 83.63 | 42.14 / 42.19 | 45.15 | 1.291 |
| Adaptive | 50.59 | 32.79 | 65.14 / 65.19 | 33.34 / 33.34 | 44.83 | 1.367 |
| Align | 50.67 | 47.41 | 48.57 / 48.79 | 33.34 / 33.34 | 44.78 | 0.945 |
| Align, 250 µs polling | 50.70 | 47.50 | 46.47 / 49.94 | 25.51 / 33.34 | 45.09 | 0.949 |

Align consumed 93.1% / 93.5% of worker publications versus 64.8% / 65.8% with Adaptive. It caught 653 of 681 waits. During 474 waits the producer submitted at least one signal. Average wait was 1.70 ms. The same network and thermal limits produced 35.6% more fresh displayed corrections than Off at 26.9% less energy per correction. Producer throughput fell 1.6%. SoC power differed by less than 1%. Keep the existing polling profile.

### No add-on

The same fixture also ran without loading ReShade or the add-on. Both orders qualified for both policies with 100% enhanced time. Compare to this separate control.

| Policy | Producer/s | Fresh/s | Age p95 ms, forward / reverse | Display gap p95 ms | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| Off | 51.55 | 35.10 | 84.84 / 82.11 | 41.70 / 42.15 | 44.71 | 1.274 |
| Local | 51.50 | 38.61 | 83.27 / 83.17 | 42.14 / 42.20 | 44.61 | 1.155 |

Local caught 213 of 230 waits and improved fresh throughput by 10.0%. High-percentile age showed no consistent improvement. Only the cooperating path can reduce how much work the game puts in front of the overlay. All results here are synthetic. Timing changes which correction appears, so the runs make no pixel identity claim.

### Direct Vulkan compute and DX12 Overlap

Repeat without ReShade, using three WGC buffers for each route. Both use the Async Hexagon worker. Vulkan imports the source directly and submits compact input preparation to the Vulkan compute queue. This trial excludes the DX12 input bridge. Both routes leave alignment off. Both orders passed the display checks.

| Route | Producer/s | Fresh/s | P95 age ms, forward / reverse | P95 gap ms | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 51.46 | 35.39 | 82.81 / 83.75 | 42.15 / 42.16 | 45.49 | 1.286 |
| Vulkan compute | 50.14 | 32.64 | 156.44 / 142.08 | 66.64 / 66.66 | 42.79 | 1.311 |

Mean stage times for fresh displayed corrections in ms. Input measures source drain to worker offer, including queue residence. Mailbox measures offer to inference start. Group selection with display because the API brackets differ.

| Route | Input | Mailbox | Inference | Publish | Publication to display¹ | Total |
|---|---:|---:|---:|---:|---:|---:|
| DX12 Overlap | 1.90 / 1.91 | 1.35 / 1.52 | 16.40 / 16.46 | 0.19 / 0.18 | 32.08 / 34.74 | 51.92 / 54.81 |
| Vulkan compute | 16.09 / 16.30 | 3.97 / 4.25 | 16.63 / 16.64 | 0.19 / 0.19 | 56.11 / 56.22 | 92.99 / 93.60 |

¹ From publication until Windows confirmed display, including time waiting for selection. Values may differ by 0.01 ms due to rounding.

Vulkan spent about 14 ms longer delivering input and another 21–24 ms longer after publication. Its whole-SoC power was 2.7 W lower but it delivered 7.8% fewer corrections per second. Separate [instrumented game runs](R21_ASYNC_VULKAN.md#calibrated-dispatch-in-clair-obscur) found long waits before the first GPU marker. These end-to-end tests cannot attribute all delay to a single driver stage.

```powershell
& $py -m scripts.async_vulkan --prime
& $py -m scripts.coop_game --plain --policies off-vk off-three --calls 8 --loops 320 --seconds 14
```
