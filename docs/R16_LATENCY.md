# r16 · Who gets the next GPU turn?

**Development checkpoint.** Keep r15 Overlap as the player default. A change
in the generated DX11 application's submission pattern gave the largest
improvement. An external overlay cannot split work a game has already
submitted. No game settings, driver settings or release binaries change here.

## What the clocks say

These are Windows 11 ARM64 tests on one Snapdragon X2 Elite Extreme at
2880 × 1800 HDR with a generated x64 DX11 scrolling window. HexEn uses
Window WGC, direct DX12, Async Local Motion and Preset B 320 → 384.
The bandwidth fixture copies the same moving crop through 272 dependent
full-image copies per frame. The separate shader test runs a half-refresh
window and a five-second burst of four offscreen dispatches per batch.
All results use timing and power counters only.

* **Ready → displayed** begins at a stable capture callback and ends at
  the Windows display event for the matched HexEn Present. It excludes
  earlier source latency and panel response. Dropped frames have no
  displayed latency. Check display FPS, drops and gap p99 alongside p95.
* New stage distributions clip CPU Present time, outstanding render work
  and the subsequent display wait to that same interval. Only stable
  displayed matches contribute. At least 20 complete records and 90%
  stage coverage are required for the stage percentiles. Percentiles
  of different intervals cannot be added.
* The [queue trace](../native/dx12_queue_trace.hpp) calibrates compute and
  direct clocks separately. Each queue resolves its own queries. A slot's
  retire fence protects the readback. The optional independent direct marker
  is unavailable with compute. The [analyzer](../scripts/dx12_residence.py)
  reports intervals before, during and between GPU markers for the
  portion still outstanding when Present started. A GPU span includes
  preemption. Time before the first marker can include resource dependencies.
  Neither identifies the owner of every cycle.
* Reanalysis of the last two archived r15 Clair Obscur Overlap runs
  yielded 631 matched stage records. P95 was 85.93 ms ready to display,
  0.18 ms in Present, 77.54 ms pending render and 13.33 ms after render
  and CPU return. No new game session was run.

## Renderer trials

The initial bandwidth trace measured a median final graphics draw of
1.13 ms with a p95 wait of 22.55 ms after both the proxy and the CPU
submission were ready. A graphics-only split moved most of the wait
ahead of the proxy. In two shader runs, 150 displayed calls spent at
least 40 ms between Present entry and display. The longest interval
was before the first GPU marker on 85, inside proxy work on 26, between
passes on 11 and inside the final draw on 28. All 926 displayed calls in
those two runs had complete stage joins.

The following are paired medians of two reversed runs per arm. Compare
within groups. Groups A and B use 12 seconds per run. C uses only the
five-second shader burst in each 15-second run.

| Group | Timed policy | Displayed FPS | Ready p95 ms | Ready p99 ms |
| --- | --- | ---: | ---: | ---: |
| A | Overlap | 28.16 | 31.99 | 39.86 |
| A | One slot | 27.84 | 31.97 | 36.22 |
| A | Isolated high-priority direct queue | 27.92 | 31.91 | 40.03 |
| B | Overlap | 27.38 | 31.92 | 39.48 |
| B | Fixed compute proxy | 27.62 | 36.59 | 44.17 |
| B | Full compute resolve and direct copy | 21.63 | 122.17 | 127.65 |
| C | Overlap | 32.58 | 70.48 | 90.55 |
| C | Packed graphics | 28.77 | 65.53 | 88.78 |

Packing records the proxy and final draw together when the router chooses
graphics. It keeps a separate early fence on compute. The lower burst
p95 came with fewer displayed frames and a worse whole-run gap p99
(87.54 vs 67.28 ms). A separate one-slot test raised shader burst p95
from 82.43 to 90.18 ms. None qualifies as a replacement default.

The FP16 composition chain rejected both unordered-access usage probes
with 0x887A0001. Using the compute queue to copy directly to this flip
buffer caused device removal in a development replay. The same commands
targeting a private texture succeeded. The retained timed variant uses
one extra FP16 texture (39.55 MiB at this size), synchronizes its reuse
and performs the copy on the owning direct queue. Its last compute marker
precedes that copy. The final transfer contributes to the completion
interval. All tested resolve pixels matched the graphics baseline, including
odd dimensions, offset crops and local refinement. Under bandwidth pressure
the compute resolve alone spanned 33–34 ms median. Microsoft's
[swapchain guidance](https://learn.microsoft.com/en-us/windows/win32/direct3d12/swap-chains)
and [queue synchronization rules](https://learn.microsoft.com/en-us/windows/win32/direct3d12/user-mode-heap-synchronization)
explain the queue ownership and fence ordering used here.

## Producer study

The producer matters. We varied how much work the **generated source**
queued ahead while holding the HexEn player fixed. One pass ran top to
bottom, then one ran bottom to top. Each run lasted 12 seconds, with
eight seconds of matched display timing. GPU marker tracing was off.
Every displayed record reported PresentMon mode 8. All four policies
completed the same 272 copies per frame. Both fence policies wait for
the preceding batch after issuing the next, which bounds the outstanding
interior work to two batches. Flush alone does not set that bound.

| Source policy | Source FPS | Overlay FPS | Ready p95 ms | Pending render p95 ms | Gap p99 ms | Drops | SoC W |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Ordinary | 32.34 | 27.59 | 32.07 | 26.22 | 71.71 | 78 | 40.13 |
| Flush every 34 copies | 32.76 | 32.32 | 23.69 | 18.11 | 58.32 | 6 | 41.12 |
| 34 copies, two batches | 32.62 | 32.59 | 15.51 | 8.52 | 41.85 | 1 | 41.02 |
| 17 copies, two batches | 32.64 | 32.63 | 7.23 | 5.06 | 37.54 | 0 | 40.83 |

These are medians of runs, except drops which are totals in the display
windows. There were no admission timeouts. The finest policy returned
7.24 and 7.21 ms p95 versus 31.97 and 32.17 ms. Fresh corrections rose
from 30.34 to 31.64/s and p95 correction age fell from 50.73 to 35.05 ms.
The extra 0.71 W is a gross system-on-chip difference across short runs.
An earlier interrupted series was discarded in full after Windows reported
occlusion and missing capture clocks. The producer report suppresses
aggregate results when displayed frames use different presentation modes.

In a separate traced test, limiting the source to 30 FPS reduced
median ready-to-display from 22.67 to 15.40 ms but p95 stayed at
31.72 vs 31.90 ms. A waitable source chain with depth one gave 32.00 ms
p95. Neither reproduced the improvement from limiting work inside a frame.

**Independent shader contention.** The next study kept the source window
at half refresh and varied a separate process. Its batch always ran four
2048 × 2048 compute dispatches. Event waits bounded each group before
the next could start. We ran each policy twice in mirrored order for 15 s.
The first three columns after the group size cover the five-second pulse.
The last two cover the session. The competing dispatch rate counts only
completed batches.

| Dispatches per group | Competitor dispatches/s | Overlay FPS | Ready p95 ms | Age p95 ms | Timeouts |
| --- | ---: | ---: | ---: | ---: | ---: |
| 4 | 81.51 | 32.61 | 73.17 | 91.95 | 0 |
| 2 | 80.89 | 41.44 | 71.56 | 74.76 | 0 |
| 1 | 70.77 | 51.88 | 59.97 | 59.52 | 1 |

Pairs preserved 99.2% of competing throughput and improved overlay FPS
in both orders. Their latency advantage reversed in the second order
(69.09 vs 64.80 ms). Single dispatches reduced the competing workload's
throughput by 13.2% and had a timeout. This tradeoff is specific to this
workload. Test finer GPU-side partitioning that preserves concurrency
before adopting a shader policy.

## Motion warp and r17 gates

Try the [visual replay](R15_PIPELINE.md#clair-obscur-admission-and-source-starvation)
with the native toolchain from a source checkout.

```powershell
& .\.venv\Scripts\python.exe -B -m scripts.warp_preview
Invoke-Item .\results\warp\index.html
```

The offline page plays three observations followed by the withheld target.
It uses the native CPU estimator and sampler. Change pan direction, step
size, foreground motion, or the next camera movement. Full-step prediction
won all four steady-pan cases and lost all eight sudden stops and reversals
in the 8-bit preview. The optional overlay marks eligible tiles. Individual
bilinear taps can still veto movement.

A new timing check asks whether the real base had already reached display
at the hypothetical warp deadline. It measures a conservative visible-base
policy and cannot grant a swapchain slot. In the two group C Overlap runs,
15 of 770 stable histories left 8 ms of room, and **zero** had a visible
base by the deadline. The archived pair of game runs had five such visible
bases among seven openings. Keep prediction offline until a workload
shows enough opportunities with an owned base, a free slot, stable motion
and no delay to the next real capture.

[Team Orders](R17_COOPERATIVE.md) implements cooperative pacing where the application
owns its render loop. Start with two bounded batches and measure the
actual workload before choosing the batch size. Do not copy a synthetic
command count into a game. For ordinary games,
compare scheduling in matching presentation modes and require better
display tails without losses in displayed cadence, fresh corrections,
source pacing or sustained energy. No driver override or process injection
is required by these tools.

## Reproduce

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -B -m scripts.run_universal_overlay --build-only
& $py -B -m scripts.pace_dx11 --producer-study --seconds 12 --rounds 2 --hdr auto --measure-energy --thermal-samples
& $py -B -m scripts.renderer_report results/pace-dx11/RUN
& $py -B -m scripts.pace_dx11 --producer-study --shader-pulse 4 --seconds 15 --rounds 2 --hdr auto --measure-energy --thermal-samples
& $py -B -m scripts.renderer_report results/pace-dx11/RUN
& $py -B -m scripts.pace_dx11 --preset 2x_320_384 --hdr auto --scene half-refresh --shader-pulse 4 --seconds 15 --rounds 2 --display-events --dx12-queue-trace --measure-energy --compositors dx12-direct-clock-overlap dx12-direct-clock-pack-overlap
& $py -B -m scripts.renderer_report results/pace-dx11/RUN --overlay-only
& $py -B -m scripts.dx12_residence results/pace-dx11/RUN
```

Replace RUN with each printed directory name. For group A choose the
bandwidth scene without a shader pulse and use the Overlap control with
`dx12-direct-clock-one-overlap` and `dx12-direct-clock-isolated-high-overlap`.
For B add `--include-retired` to reproduce the historical control. Use `dx12-direct-clock-resolve-overlap` then `dx12-direct-clock-fixed-overlap`.
The variants are timed, no-preferences lab controls. Keep the display awake
and unobstructed throughout.
