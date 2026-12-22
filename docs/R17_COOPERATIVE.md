# r17 Team Orders · Combined r16 and r17 release candidate

**Pit wall to driver. Leave a gap for the next car.** In this build the
renderer can volunteer to limit how much unfinished work it sends to Adreno.
The renderer must own its queue and know where a unit of work ends. No
injection, game patch, driver override or change to a game's presentation
loop occurs when you launch HexEn.

## Release notes

* **For players** · Existing bundles work. Stay on Auto for DX12 Overlap
  on eligible X2 configurations. DX11 and Compatible remain available. No
  new runtime dependency, experimental warp button or Vulkan switch.
* **For developers** · The [r16 investigation](R16_LATENCY.md) covers
  capture-ready to display timing, queue calibration, experimental DX12
  render paths and an offline motion replay. r17 adds opt-in DX11, DX12
  and Vulkan producer helpers, repeatable queue studies and a local
  scheduling tuner. Together they form one candidate.
* **Still open** · Live camera prediction requires a visible base, a free
  slot and reliable motion. A full Vulkan capture, reconstruction and
  presentation path would need an independent image and HDR parity test.
  The Win32 surface probe on this driver returned composite alpha mask 1
  (opaque only). Optical flow, QCOM block matching and tile memory have
  [different evidence levels](R15_PIPELINE.md#optical-flow-and-virtual-views).
  This candidate measures native Vulkan as a competing producer with
  DX12 observing the effect. The player continues to use DXGI.

## Integrate in an application you control

Include [hexen_cooperative.hpp](../native/hexen_cooperative.hpp) in C++17.
Use one object per submitting thread and queue lifetime. Start once. Choose
boundaries where earlier GPU commands can finish without any later CPU
submission. Never block on work that needs the thread you're about to park.

```cpp
// Members of a renderer with its own D3D12 device and command queue.
hexen::coop::Dx12 pacing;
// During setup. Use an empty Policy to leave the helper off.
bool enabled = pacing.start(queue, {unitsPerGroup, maxInFlight, waitBudgetMs});
// After each complete, independently executable part of a frame.
queue->ExecuteCommandLists(count, lists);
if (enabled)
    enabled = pacing.step(lastPartOfFrame) == hexen::coop::Status::active;
```

For DX12 hosts with independent closed direct lists, `submit_groups` can
also divide one array across a requested number of submissions. The final
groups may be smaller. For example, this splits 32 lists into four calls.

```cpp
// Use only at boundaries with explicit state transitions and independent work.
if (!hexen::coop::submit_groups(queue, lists, 32, 4)) {
    // Validation failed before submission. Handle the invalid input here.
    return;
}
// Signal your normal resource lifetime fence after the last group.
```

Zero groups preserves one submission. This helper does not wait, signal
fences or limit depth. Retire resources with the host's existing fence.
Changing execution boundaries can change implicit resource decay. Do not
split dependent lists, open render passes or outstanding split barriers.
Four groups kept the best balance between dropped frames and competing
throughput in the [clean fixed-list test](R20_DISPLAY.md#clean-cooperative-run).
Start there for a host experiment and retain the single submission as a control.
The helper defaults to one submission.

For DX11 use `hexen::coop::Dx11`, pass the immediate context at startup and
call `step` after each unit. The DX11 helper signals a fence and flushes at
the boundary. On DX12 it signals the supplied queue. A depth of two permits
the second batch to be submitted before waiting for the first. One waits
after every group. The last flag closes a partial group. Depth must be
1–8 and each wait 1–1000 ms. Choose a budget compatible with your host's
deadline. The lab uses 1000 ms to detect faults. Unsupported startup leaves
the renderer alone. Timeout or failure disables that limiter. Inspect status
and handle device loss in the host. Preserve the host's own allocator,
resource and presentation fences. See Microsoft's
[fence event contract](https://learn.microsoft.com/en-us/windows/win32/api/d3d11_3/nf-d3d11_3-id3d11fence-seteventoncompletion)
and the [byte readback test](../tests/cooperative.cpp).

For Vulkan 1.2 include [hexen_cooperative_vk.hpp](../native/hexen_cooperative_vk.hpp)
after the Vulkan headers. Enable the timeline semaphore feature. Give each
queue an exclusive timeline starting at zero and one `Timeline` object with
a depth of 1–8. Signal `next()` on the last submission of each group. Only
after a successful submit call `submitted_group(last, timeoutNs)` with a
finite 1–1,000,000,000 ns budget. Passing true waits through the current
group. On timeout or error stop submitting through the helper and recover
using your own completion tracking before reuse. Keep image barriers,
external synchronization and presentation waits in the host. See the
[working submissions](../tests/vulkan_producer.cpp), Khronos
[timeline sample](https://docs.vulkan.org/samples/latest/samples/extensions/timeline_semaphore/README.html)
and [synchronization examples](https://docs.vulkan.org/guide/latest/synchronization_examples.html).

## Bench notes

Synthetic Snapdragon X2 Elite Extreme, Windows build 28000, 120 Hz, AC.
The DX11 source copies the same image 272 times per frame. With the helper
at 17 copies per group and depth two, capture-ready to displayed p95 was
7.18 and 7.18 ms. The last control switched flip modes. The tuner rejected
the whole comparison. The earlier [common-mode r16 baseline](R16_LATENCY.md#producer-study)
measured 32.07 → 7.23 ms and 78 → 0 drops across two measurement windows.
A host with other shaders, deadlines or power limits needs its own tuning.

The offscreen test submits 64 KiB transfers to DX12 direct, compute and
copy queues together. Times end at CPU observation of fence completion.
They include wake-up delay and exclude capture and display. Each contender
runs four 2048 × 2048 dispatches per batch for five seconds. We retain
complete overlapping samples and reverse trial order. Compare policies
within one API. DX11 has a distinct driver path and final completion query.
Vulkan selects the native Qualcomm adapter matching DXGI by LUID, family
0 for graphics plus compute and 1 for compute only. All Vulkan variants
checked the final image outside the timing window (checksum 49558949).

**What actually helps?** The synchronization study kept one dispatch per
submission throughout. Each number is the median of two run p95s, in ms,
except the last column which counts completed dispatches per second.

| Vulkan family | Host wait / depth | DX12 direct | Compute | Copy | Dispatches/s |
| --- | --- | ---: | ---: | ---: | ---: |
| Graphics | Timeline / 1 | 10.58 | 10.65 | 10.57 | 89.16 |
| Graphics | Fence / 1 | 10.31 | 10.40 | 10.32 | 89.00 |
| Graphics | Timeline / 2 | 16.72 | 25.49 | 16.74 | 89.25 |
| Graphics | Timeline / 4 | 16.81 | 16.86 | 16.88 | 88.61 |
| Compute | Timeline / 1 | 10.35 | 10.53 | 10.47 | 89.44 |
| Compute | Fence / 1 | 10.68 | 10.74 | 10.69 | 89.24 |
| Compute | Timeline / 2 | 17.74 | 26.22 | 17.79 | 89.32 |
| Compute | Timeline / 4 | 18.20 | 18.33 | 18.13 | 88.59 |

One in flight reduced the time other queues waited. A fence gave similar
results to a timeline at that depth. Neither changing families nor breaking
up command buffers alone guaranteed shorter waits. Depth two was especially
costly on the DX12 compute probe. This experiment cannot identify which
physical engines ran concurrently.

**Batch size study** · The control waits once per four dispatches. The
one-dispatch Vulkan variant uses a timeline and waits after each dispatch.
The DX11 variant uses intermediate fences and retains its end query.

Each cell lists both orders in milliseconds. Set 2 repeats the study with
the reusable DX11 limiter in the competing shader process.

| Producer | Direct p95, four | Direct p95, one | Direct p99, four | Direct p99, one |
| --- | --- | --- | --- | --- |
| DX11 1 | 16.28 / 17.69 | 10.83 / 10.87 | 17.83 / 23.87 | 11.24 / 15.83 |
| VK graphics 1 | 10.53 / 16.18 | 10.74 / 10.36 | 17.14 / 17.93 | 11.15 / 10.91 |
| VK compute 1 | 17.13 / 16.36 | 10.88 / 10.51 | 21.06 / 18.94 | 10.99 / 10.97 |
| DX11 2 | 17.80 / 17.53 | 10.85 / 10.86 | 24.41 / 25.31 | 11.04 / 11.56 |
| VK graphics 2 | 15.97 / 10.32 | 10.85 / 10.19 | 18.18 / 17.33 | 11.05 / 10.99 |
| VK compute 2 | 10.41 / 15.61 | 10.60 / 10.75 | 15.78 / 17.78 | 10.91 / 11.02 |

The one-dispatch policy improved direct p99 in all eight Vulkan pairings
(10.91–11.15 ms versus 15.78–21.06 ms). Its p95 gain failed to repeat in
every order. Set 1 selected the compute-only challenger. Set 2 kept both
Vulkan controls. DX11 qualified for the offscreen challenge twice. Screening
the older common-mode display runs chose 17-copy pacing and rejected the
single-dispatch DX11 shader policy on throughput and timeout grounds.
Those older runs lack platform keys and are diagnostic only. Windows locked
during the new Vulkan display series, so there is no matched Vulkan
ready-to-display result. No game performance claim follows from this test.

## Reproduce and tune

Use the build toolchain, Python environment and Vulkan-Headers include
directory. Set `HEXEN_GLSLANG` to the path of glslang.exe if it isn't
already in the local Vulkan tool folder. The offscreen study needs no
models. The displayed test needs the x64 fixture compiler, a built ARM64
player, local B 320 → 384 bundle, PresentMon, power counters and an
unobstructed, unlocked HDR desktop. Use the directory printed by each run.

```powershell
$py = ".\.venv\Scripts\python.exe"
$vk = Join-Path $env:VULKAN_SDK "Include"
& $py -B -m scripts.graphics_lab --panel --wgc --vulkan-include $vk
& $py -B -m scripts.queue_lanes --vulkan-include $vk
& $py -B -m scripts.queue_lanes --vulkan-include $vk --sync-study
& $py -B -m scripts.tune_pipeline --screen-soc results/graphics/BATCH_RUN
& $py -B -m scripts.pace_dx11 --producer-study --seconds 12 --rounds 2 --hdr auto --measure-energy --producer-duel bandwidth-fine
& $py -B -m scripts.pace_dx11 --producer-study --seconds 15 --rounds 2 --hdr auto --measure-energy --shader-pulse 4 --vulkan-include $vk --vulkan-lane async --confirm-offscreen results/graphics/BATCH_RUN
& $py -B -m scripts.tune_pipeline --screen-soc results/pace-dx11/DISPLAY_RUN
```

`--confirm-offscreen` selects a qualifying challenger from the batch
study for a fresh display comparison. Omit both Vulkan flags for a DX11
challenger. If no challenger qualifies the command stops. For an explicit
experiment replace confirmation with `--producer-duel vk-async-one` on
the async Vulkan lane. Omit both options to compare all policies.

The [local tuner](../scripts/soc_scope.py) stores a decision in
`results/soc` keyed by platform, build, AC and saver state, primary refresh,
workload and candidate set. Queue studies include Vulkan adapter, driver,
queue families and output checksum. Display trials add player, configuration,
resolution, pipeline, actual capture and flip mode. A changed platform or
producer build requires a new batch study for automatic confirmation.

* Offscreen, require at least 5% lower direct p95 in **both** orders.
  Retain 95% of competing dispatch throughput and allow at most 10% plus
  1 ms regression in compute and copy p95. Each family has its own control.
* On display require 5% lower ready p95 in every paired trial, zero
  admission timeouts, matching modes and complete metrics. Preserve 97%
  of source and displayed FPS, 95% of freshness and pressure throughput.
  Allow up to two additional drops, 10% plus 1 ms in source or display
  p99 gaps and correction age p95, and 8% in gross SoC power per pair.
* Choose the largest worst-case gain, then median gain. Missing evidence
  blocks promotion. A null winner retains the control. Synthetic choices
  cannot be installed as player profiles. Confirm in a real cooperating
  application over sustained load before adopting a policy.
