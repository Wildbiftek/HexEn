# r24 Clean Air · when to wait for Hexagon

Keep **DX12 Overlap** and **cooperation Off** as defaults. Local waits briefly for an inference already in flight. Align also uses the [cooperative add-on](COOPERATIVE_ADDON.md) to pace game submissions. A correction is fresh when Windows confirms display of a new enhancement result. The game can present a new base image while reusing a correction.

## Clair Obscur on Windows ARM64

**Compatibility warning.** On the X2 Elite Extreme, two launches with the full ReShade 6.9.1 runtime ended with Windows reporting an access violation in that runtime. The log ended during startup without recording the HexEn add-on loading. The exact cause is unresolved. After removing the temporary installation and verifying the original directory listing, normal startup succeeded. No Align gameplay measurements exist for this test. Avoid installing that runtime for this title. Selecting Off in HexEn cannot prevent a crash during game startup.

The external player ran without ReShade. Preset B 320 → 384, Async DX12 Overlap, r24 area averaging, Local Motion, thermal guard, Window WGC, 2880 × 1800 HDR. Two 11-second runs per setting with order reversed. All six traces had complete ordered Mode 8 events with no flagged calls. Rates and energy use the matched power window. Counters for checks and hits include startup. A separate interrupted comparison with host uploads is excluded.

| Mode | Game presents/s | Fresh/s | Age p95 ms, forward / reverse | Display gap p95 ms | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| Off | 24.29 | 22.88 | 92.55 / 89.85 | 75.38 / 75.37 | 49.43 | 2.161 |
| Local | 24.66 | 22.98 | 99.42 / 104.02 | 83.74 / 83.69 | 48.07 | 2.091 |
| Local + slack polling | 23.92 | 22.19 | 95.32 / 91.58 | 83.33 / 75.39 | 48.73 | 2.196 |

Local waited **once**, for 1.99 ms. Fresh throughput improved in one order and fell in the other. The two Off runs had 23 repeated selections, none with a known single successor arriving within 3.8 ms while already running. Most work finished well before selection. With Off, mean inference took 16.7–16.8 ms, followed by 21–24 ms from publication to the presentation API and another 23 ms to display. Focus future work on those two waits. The small power differences cannot be attributed to Local from these runs.

## Generated HDR retest

The follow-up player uses the normal unlock-then-notify path unless it is about to wait. Local also avoids the add-on lock. Slack polling skips setting the ordinary first-pass poll duration just before requesting zero polling. None of these changes alter precision, network selection, or the area proxy. These changes were tested on generated input after gameplay.

The x64 fixture loads the runtime in its own test directory, including for Off. Eight submissions, 32 strips, 320 iterations, same HDR size and model, 12 seconds per setting in both orders. All six display traces qualified, with 100% enhanced time.

| Mode | Producer/s | Fresh/s | Age p95 ms, forward / reverse | Display gap p95 ms | SoC W | J/fresh |
|---|---:|---:|---:|---:|---:|---:|
| Off | 51.92 | 33.36 | 75.52 / 74.74 | 41.66 / 41.67 | 44.43 | 1.332 |
| Local | 51.97 | 37.21 | 80.14 / 81.54 | 41.67 / 41.67 | 43.99 | 1.182 |
| Align | 51.23 | 49.60 | 47.75 / 48.79 | 25.03 / 25.02 | 44.01 | 0.887 |

Local caught 166 of 171 waits, but age rose in both orders. Align caught 176 of 179 waits. The producer slowed 1.3% while fresh corrections rose 49%. The fixture has frequent, predictable submission boundaries. These numbers cannot predict whether an independent game is compatible.

## First-pass polling

Two headless generated replays compared the original and revised lab players with `--slack-eco` enabled on both. The input was the 16-frame moving pattern from `scripts.pace_contention.pattern` at 24 Hz, Async B 320 → 384, eight threads with Share CPU, Local Motion, no extra synthetic pan and one second of warm-up. These are CPU-composited replay counters, separate from display-confirmed corrections.

| Order | Mean QNN call thread CPU ms/effect, original → revised | Mean SoC W, original → revised |
|---|---:|---:|
| Original first and last, 10 s per run | 1.007 → 0.130 | 9.11 → 9.02 |
| Revised first and last, 14 s per run | 0.743 → 0.371 | 9.17 → 9.70 |

Both builds yielded 20.97–20.99 fresh corrections/s. CPU time inside the measured QNN calls fell consistently, but whole-SoC power changed direction. Keep slack polling opt-in. The measurements do not establish a battery-life benefit.

## Reproduce

Use the [lab build](COOPERATIVE_ADDON.md#build-from-source). For a running game, use the numeric process ID and keep the window in focus. The PID mode never installs an add-on or captures images to disk. Its default comparison uses Off and Local.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.async_vulkan
& $py -m scripts.coop_game --pid $gamePid --policies off local local-slack --seconds 11
& $py -m scripts.coop_game --policies off local align --calls 8 --loops 320 --seconds 12
```

The HTML report counts near misses where a repeated selection is followed by a single accepted publication, already running at selection and ready within the configured wait cap. Replaced intermediate publications cannot be timed from these records. This count is diagnostic only.

## Qualcomm motion support

The X2-90 Vulkan probe reports block matching and window matching. The [shadow modes](R21_ASYNC_VULKAN.md#qualcomm-motion-search) measure vectors without steering the displayed image. [QCOM image processing 2](https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_image_processing2.html) provides matching operations. [QCOM frame extrapolation](https://registry.khronos.org/OpenGL/extensions/QCOM/QCOM_frame_extrapolation.txt) is an OpenGL ES API. The tested Vulkan driver advertised no corresponding frame-extrapolation extension. The [motion warp demo](R16_LATENCY.md#motion-warp-and-r17-gates) remains offline. There is no QCOM framewarp toggle.
