# r21 · DX12 and Vulkan on the same generated frames

**Keep DX12 Overlap in the player.** On an X2 Elite Extreme on AC, Vulkan finished more two-pass corrections per joule in the lighter workload. Under sustained copy pressure the host's batch size mattered more than the renderer. These experiments compare two Sync labs. Neither switches the Async player or changes a game.

## What is paired

The x64 DX11 producer draws the same scrolling FP16 card at a given 16-bit source ID. Each ID indexes the timestamp before waiting, the scene sample after waiting and the source Present. Every run starts its own producer. For each shared ID subtract the two ages measured from their respective scene samples. Only the first observed display per ID contributes to the paired median. Compare all submitted IDs separately, including any with missing display times.

Both backends use the same WGC and Hexagon input code, scRGB at 2880 × 1800 on the 120 Hz desktop, local B weights, Balanced and 1.35×. The one-slot light producer and the bandwidth producer both run 12 synthetic x64 CPU workers. The latter also runs 272 dependent full-frame copies. DX12 uses a waitable flip chain, the shared HLSL reconstruction and a linear input buffer. Vulkan reads buffers directly and writes a storage image on its swapchain. The DX12 fence and Vulkan present-ID wait measure different things. Only independent Windows display events are compared for display timing.

A preflight checks finite RGB, opaque alpha and an actual neural edit. The final builds also compare sampled RGB against an independent scalar reconstruction at a tolerance of 0.002 scRGB. The maximum error on the lighter two-pass controls was below 0.00098. This is a sampled check, with no pixel files saved. The early 34-copy API comparison predates the scalar check.

### Lighter producer · B 320 → 384

Each cell gives the two orders. The source delivered about 120 frames/s. Each arm ran for 12 s, with the first second and final two seconds excluded from the display join. The table uses whole-SoC power including the synthetic producer.

| Renderer | Distinct submissions/s | Reported age p50, ms | Reported age p95, ms | SoC W | mJ/distinct submission |
|---|---:|---:|---:|---:|---:|
| DX12 | 39.10 / 38.67 | 49.86 / 49.85 | 58.23 / 58.31 | 22.49 / 22.97 | 575 / 593 |
| Vulkan | 52.69 / 52.52 | 41.55 / 41.56 | 49.94 / 49.95 | 25.47 / 25.25 | 483 / 481 |
| Vulkan, Share CPU and zero FastRPC polling | 51.34 / 50.88 | 41.57 / 41.58 | 49.96 / 49.99 | 25.43 / 23.75 | 495 / 467 |

On **109 and 107 common timed IDs** Vulkan was earlier by a median 8.29 and 8.30 ms. On **135 and 150 common submitted IDs** the median advantage at submission was 2.40 and 4.01 ms. The observed render fence advantage was 6.90 and 7.53 ms. GPU work and capture deserve more attention than graph changes here. In the first order median Hexagon time was 15.52 vs 15.45 ms, capture was 3.21 vs 0.94 ms and CPU copy was 1.61 vs 1.51 ms.

More frequent work cost power. Vulkan's measured GPU rail rose from 0.48–0.50 to 1.55–1.58 W and the NPU rail from 3.03–3.08 to 3.92–3.93 W. Total SoC energy per distinct submission fell 16–19%. Sharing CPU and turning off polling together slowed inference and did not consistently save energy. Keep the existing polling policy.

**Counter conflict.** PresentMon flagged 73 and 81 DX12 calls as dropped. DXGI reported those same 154 present counts with refresh counts. Display ages above describe the timed subset and may be biased. Neither a physical display rate nor energy per displayed frame can be inferred. The report preserves both observations and blocks automatic selection.

A DX12 compute dispatch followed by a resolve copy left median age near 50 ms. The driver rejected the direct waitable UAV configuration. Preparing the next source during fence retirement gained about 5% throughput but pushed p95 to 66.4–66.5 ms from 58.3 ms. Both alternatives remain lab controls.

### Single pass · B 384

In two sequences with opposite initial API order, the first Vulkan trial stopped producing PresentMon records at 119–120 events. Reject those display comparisons. All four trials per backend still supplied valid submission timing and power. DX12 submitted 54.69–55.09 distinct IDs/s at 21.43–22.87 W, Vulkan 57.21–58.21 at 21.79–23.29 W. The energy ranges overlap. Two complete second rounds showed an exploratory 16.6 ms median advantage for Vulkan on 164 and 138 common timed IDs, subject to the same DXGI conflict. They cannot qualify a policy.

## Cooperating host under bandwidth pressure

Keep the total work fixed and limit the producer to two outstanding groups. The copy count is specific to this synthetic host. These numbers are not a command-list count for games.

| Copies per group | Backend | Reported p50 age, ms | p95 age, ms | SoC W | mJ/distinct submission |
|---|---|---:|---:|---:|---:|
| 34 | DX12 | 109.76 / 109.20 | 124.45 / 124.89 | 42.54 / 39.67 | 2414 / 2222 |
| 34 | Vulkan | 114.61 / 115.08 | 127.86 / 129.77 | 38.76 / 39.06 | 2165 / 2201 |
| 17 | DX12 | 102.32 / 101.28 | 116.19 / 112.33 | 40.01 / 40.11 | 2296 / 2272 |
| 17 | Vulkan | 103.64 / 105.17 | 115.28 / 116.29 | 41.67 / 40.64 | 2348 / 2290 |

DX12 led by 4.53 / 5.24 ms on 154 / 157 shared IDs with 34-copy groups. At 17 copies it led by 0.91 / 4.40 ms on 154 / 156 IDs. No drop flags occurred in these eight runs. Source throughput was about 18 frames/s. In a separate mirrored DX12 sweep, 68-copy groups worsened p95 to 141–145 ms.

**Smaller batches helped latency.** In a direct DX12 comparison, 34 → 8 reduced p95 from 124.16 / 121.62 to 108.57 / 107.43 ms. The median paired gain was 12.48 / 12.23 ms across 141 / 140 IDs. Median capture drain to submission fell from about 27 to 21 ms. Throughput held within 1.3%, but energy rose from 2221 / 2284 to 2289 / 2365 mJ per submission. This is a latency option for a cooperating host, with an energy cost.

The final 8-copy comparison measured DX12 at 97.09 / 97.91 ms median and 39.09 / 39.73 W. Vulkan measured 98.32 / 101.13 ms and 39.19 / 39.61 W. Both were near 17.5–17.8 distinct submissions/s. On matched IDs DX12 led by 1.44 / 4.39 ms. Enabling Share CPU and disabling FastRPC polling together added 2.55 / 1.54 ms to DX12 and changed energy in opposite directions. No backend or polling change passed both orders.

## Reproduce and interpret

Use the [capture prerequisites](R21_REFRESH.md#reproduce-the-capture-tests) plus the local PresentMon SDK and service. Use an unlocked desktop with no other game. The runner uses generated windows, a private B bundle and numeric traces in `results/vulkan_ext`. No administrator trace or saved source image is required.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.renderer_duel --build --arms dx12 vulkan vk-eco --seconds 12
& $py -B -m scripts.renderer_duel --single --seconds 12
& $py -B -m scripts.renderer_duel --scene grouped --seconds 12
& $py -B -m scripts.renderer_duel --scene fine --seconds 12
& $py -B -m scripts.renderer_duel --arms dx12 --scene grouped --batches 34 8 --seconds 11
& $py -B -m scripts.renderer_duel --arms dx12 dx-eco vulkan --scene small --seconds 11
```

The first arm is the reference. The second round reverses the order. Use `--groups` with `--scene grouped` for the 34, 17, 68 sweep. The report includes source IDs, paired differences, DXGI refresh gaps, per-rail watts and the workload fingerprint. Gross energy integrates power between actual sensor samples inside the trimmed interval and counts distinct submitted source IDs between exactly those endpoints. Sensor cadence is about one second. No instantaneous energy is attributed to a specific frame.

Only one swapchain with at least 97% call coverage is accepted. A match requires a timestamp within that API call. A candidate needs complete coverage, no counter conflict, the scalar check, two orders, no median or energy regression, at least 5% lower p95 age, at least 97% of source and submission rates, no added drop flags and at most 10% higher p95 display interval. Results always have `installable=false`. If display tracing fails, run `python -B -m scripts.renderer_duel_report <run-folder> --submissions-only` for an independent report without display claims.

The [Async Vulkan player study](R21_ASYNC_VULKAN.md) follows up with alignment, capture exclusion, resize recovery and sustained power trials. Confirm focus recovery and repeat in games before any player switch. Resolve the display-counter disagreement before scoring delivered freshness. The short synthetic comparisons cannot establish battery life, thermal equilibrium or performance on other drivers.
