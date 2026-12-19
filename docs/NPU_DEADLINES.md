# Hexagon power scheduling at a fixed frame rate

**Reading the meters.** Separate the NPU rail from the SoC and system rails. The [r13 power runs](R13_DISPLAY_LAB.md#clair-obscur-and-power) measured the complete system on AC. Their results cannot predict unplugged runtime.

The overlay enables the deadline guard at **60 Hz** by default on unified,
real-time Sync presets. Launch normally with `.\HexEn.ps1`. The guard
always starts in BURST. It can request duty cycling when the measured
work fits the budget. Energy savings have not been measured.

## In-game controls

Press **Insert** and use **Tools → NPU deadline** (on the main panel in r8). Click the Hz button
to cycle through common source rates. Clicking the rate also enables the
guard. Set the actual game rate, which can differ from the display refresh
rate. The overlay saves changes with its preferences and pinned profiles.
Old profiles inherit the global setting. Command-line rate overrides apply
to the current launch until changed in the panel.

With [Foveated NR](../QUICKSTART.md#foveated-nr-experimental), the guard
uses the grid that actually runs. For **448 → 384×224**, compare the
deadline behavior with uniform 384 at the same source rate. Record both
grids and the center size when reporting timing or power.

| Panel status | Meaning |
|---|---|
| BURST | Running at the usual active setting while checking for enough headroom. |
| Duty | The driver accepted the duty-cycle request. |
| Fallback | Timing regressed or a duty vote failed. BURST remains the target. |
| Idle or Paused | The source is idle or enhancement is paused. |
| Async or Tiled | The guard is suspended. Switch back to real-time Sync to resume. |
| Off or N/A | The guard is disabled or the power interface is unavailable. |

For a custom rate or a one-launch opt-out, run one of these commands.

```powershell
.\HexEn.ps1 --npu-deadline-hz 90 --preset 2x_320 --threads 8
.\HexEn.ps1 --sync --no-npu-deadline
```

The rate flag accepts integers from 15 through 240 Hz and selects sync
mode. It does not pace the game, skip frames or change model precision.
Changing rates starts a fresh qualification window. Turning the guard off
restores BURST during active frames and leaves the separate idle policy
enabled. Use `--sdk-htp` to select the SDK runtime for a local comparison.

## How it works

1. The overlay begins at the existing maximum BURST setting. It measures
   32 actual sync inferences from frame processing through composition.
   Reused corrections do not qualify. The timing excludes display waits,
   upload and scanout, so this is a processing budget within the overlay.
2. All 32 must fit the budget, with at least 0.75 ms left at the second
   slowest sample. The overlay then requests QNN DCVS V3 duty-cycle mode.
   The bus and core retain MAX as the target and ceiling. The minimum
   becomes SVS2 and sleep is permitted. The driver manages the gaps.
   FastRPC polling, HMX timeout, the two-pass chain and image math remain
   unchanged. There is no extra timer or new worker.
3. Two misses in a 32-inference window restore BURST immediately. At each
   window boundary, mean QNN time more than 0.20 ms above the baseline or
   processing p95 more than 0.50 ms above it also triggers fallback.
   A fallback stops new trials until the preset, rate or mode changes,
   or the idle policy resets the guard.
   The existing 500 ms idle policy takes precedence.

Use `power_audit.deadline` in session JSON to check accepted transitions,
vote errors, fallback status and the fraction `duty_frames / inference_frames`.
The counts cover actual inferences after replay warmup. Entry and exit
counts and switch time include warmup. A successful vote means the driver
accepted the request. It does not measure clock residency or watts.
For headless sync replay, `sync_replay.over_budget` compares all completed
frames including control overhead against the requested replay interval.

## X2 Elite Extreme measurements

QAIRT 2.53 SDK HTP, Preset B `2x_320`, 2880×1800 native composition,
eight threads, 800 µs polling, 20 changing frames with no reuse, 60 Hz.
The final four runs used guarded / BURST / BURST / guarded order, two
seconds of warmup and ten seconds measured per run. Timings are the
means of the two run statistics for each configuration.

| Metric | BURST | Guarded |
|---|---:|---:|
| Fresh effects per second | 60.00 | 60.00 |
| Median QNN pair time | 12.755 ms | 12.753 ms |
| p95 QNN pair time | 13.149 ms | 13.124 ms |
| p95 processing time | 15.79 ms | 15.70 ms |
| Frames over 16.67 ms | 7 / 1,200 | 3 / 1,202 |
| Process CPU time per effect | 13.61 ms | 12.47 ms |
| Coordinator CPU time per effect | 2.76 ms | 2.72 ms |

The driver accepted both requests. Duty mode covered 601 and 231 frames
respectively, 832 of 1,202 combined. The second run fell back to BURST.
These figures compare complete policies, including fallback. The earlier
seven-second rounds in reverse order showed **3.9% higher** process CPU
time per effect with the policy. The final rounds showed **8.4% lower**
CPU time. The small sample and unavailable NPU and SoC power rails do
not establish a consistent CPU or energy saving.

With a 120 Hz target on the same pair, all 193 measured inferences
exceeded the 8.33 ms budget. The controller stayed at BURST. A separate
60 Hz single-pass 320 run qualified and completed all 181 measured frames
in duty mode without a miss. The parity fixture compared eight sync
frames each on Preset B `1x_320`, `2x_320`, `2x_320_384` and Preset A
`2x_320`. All 32 matched byte for byte under the accepted duty vote.

Two alternatives stayed out of the build. Explicitly switching DCVS down
and up around every frame cost 2.03 ms per pair of votes and missed 228 of
231 processing deadlines. Combining the guard with 400 µs fixed polling
raised mean run p95 processing time from 15.62 to 15.87 ms.

## Reproduction

The December 12 default-on smoke test used a four-second measured
window after one second of warmup with 20 changing inputs. At 60 Hz
the SDK replay of B `1x_320` recorded 241 duty frames out of 241
inferences and no misses. The same input cadence with a 120 Hz budget
and B `2x_320` missed all 241 deadlines and never entered duty mode.
Async and the explicit opt-out made zero duty requests. The
`repeat_equiv` fixture also checked the return to BURST on B `1x_320`,
B `2x_320`, B `2x_320_384` and the staged A `2x_512` trial. The driver
accepted both transitions, and each sync sequence matched all eight
reference frames. The compiler was active during these functional
checks. Use separate, unloaded runs for latency comparisons.

From the source workspace with the local replay corpus, the sustained
benchmark includes a matched pair for testing with Windows Energy Meter
access. Its concurrent D3D11 workload and fast composition differ from
the native headless timing experiment above.

```powershell
.\.venv\Scripts\python.exe -m scripts.benchmark_sustained_session --headless-replay --seconds 90 --threads 8 --preset 2x_320 --arms sync sync_deadline_60
```

For the native timing comparison, pass a list of distinct local 2880×1800
BGRA files to `--bench-sustained-replay`. Repeat with the deadline flag
replaced by `--no-npu-deadline` and a separate output path. The native executable needs the same
runtime environment as the launcher.

```powershell
& bin\universal_hexagon_overlay.exe --config models\dlss5_presetb_unified --threads 8 --preset 2x_320 --native --sync --npu-deadline-hz 60 --bench-sustained-replay frames.txt --no-synth-pan --replay-hz 60 --warmup-seconds 2 --session-seconds 10 --session-log guarded.json
```

The short `--verify-energy-candidates repeat_equiv` fixture with the
deadline flag directly requests duty mode on the candidate sync path so
that output parity is checked under the real vote. Live operation always
requires the full qualification window.

## Idle during repeated frames

In the source panel, **Effect off** still permits a [lens-only preview](../QUICKSTART.md#dockable-lens-and-ticker). The preview can request two passes while the glass covers a captured pixel. Dragging over a static frame reuses the latest output. Only the glass counts for overlap. The ticker, flames and transparent corners do not keep inference active. For a bypass baseline, right-click the glass to hide it or close the panel.

At 500 ms without a new inference, the overlay can request an idle vote and
drop FastRPC polling to zero even if capture is still busy. The cache check
now precedes the wakeup. Both full misses and partial mixed-pair hits restore
active votes before submitting new work. The frame still receives temporal
decoding and composition on a cache hit.

A three-second B320 two-pass replay at 15 Hz alternated a held scene with a
brief interruption. Both modes executed four graphs and reused 88 calls.
Each entered idle twice, restored once and finished with polling at zero.
The same runs with idle disabled stayed at 800 microseconds. All four
driver status codes succeeded. A wake transition took 0.79 ms in Sync
and 0.99 ms in Async. This measures accepted requests and wake time.
Energy savings still need a meter.

## Windows power and capture

Run `.\HexEn.ps1 --power-info` on the unlocked game desktop. The diagnostic reads power without opening a model or capturing the screen. Each available rail shows watts and its source. A null rail means unavailable. AC status and battery percentage are separate from power measurements.

The panel checks Windows Energy Meter first. For missing rails, it checks the read-only HWiNFO SM2 feed. Start HWiNFO Sensors and turn on **Shared Memory Support** in HWiNFO settings. [HWiNFO's license table](https://www.hwinfo.com/licenses/) explains the 12-hour limit for non-Pro ARM64 and 64-bit versions. HexEn never enables sharing, starts a driver or changes the HWiNFO configuration.

- A star after NPU or SoC means HWiNFO supplied that reading. The reader accepts W and mW, checks the timestamp and refuses ambiguous labels. It uses original English labels and ignores renamed display labels.
- For an unfamiliar sensor, verify the group and rail in HWiNFO. Set `$env:HEXEN_HWINFO_NPU` or `$env:HEXEN_HWINFO_SOC` to the quoted sensor-instance-reading ID printed by `--power-info`, then repeat the diagnostic. An override selects a fallback reading only. Never assign battery, CPU package or system draw to the NPU.
- Normal play samples at most about once a second when **Tools** or the mini pill is visible. The source build skips these polls on pages without power readouts. Separately requested session logging keeps its own sampler. A closed or busy HWiNFO mapping cannot block rendering. Cached watts expire on a failed read.
- `0x80070005` means Windows denied capture. Check the unlocked session, Windows screen capture permissions and the desktop hosting the game. Auto mode tries window WGC and then monitor WGC for a window target. `--capture dxgi` explicitly selects Desktop Duplication. Windows may restrict both. Replay tests do not validate live capture.

To use the same PDH and HWiNFO sources during a timed session, add `--native-power` to `--measure-energy`. This selects a low-frequency native sampler for NPU, SoC, system and battery measurements in place of CIM system and thermal collection. Per-correction energy uses the sensor's own poll time when available. Duplicate timestamps are counted once and a change of provider invalidates the affected rail for that run.

```powershell
.\HexEn.ps1 --sync --measure-energy --native-power --session-log results\game-power.json --session-seconds 90
```

## Matched QNN sessions

Run this from a normal interactive terminal with the game visible and any
previous overlay closed. Use a unique game window title. Keep the route,
frame cap, screen brightness and AC state fixed.

~~~powershell
.\HexEn.ps1 --qnn-session --title "Returnal"
~~~

Each 30-second run uses the same window handle and PID. The first round
runs bypass, Sync BURST, Sync with a 60 Hz deadline and the same deadline
with reprojection. Round two reverses the order. The default is stock B
`1x_384`, Fast composition, eight threads and the QAIRT SDK runtime.
Override the duration with `--seconds 90` or select A with
`--config models/dlss5_preseta_unified --preset 1x_512`. For an isolated
deadline comparison append `--arms sync sync_deadline_60`. For local replay
replace `--title "Returnal"` with `--frames-list results/npu_main/unique.txt`
or your own list of 2880 by 1800 BGRA frames. Replay omits the game trace
and bypass by default.

Each completed run updates `results/qnn_sessions/<timestamp>/summary.md`
and `sustained_pacing_summary.json`. The JSON also contains display latency,
dropped presents, duty eligibility and power-source coverage when available.
Use the per-run session files to inspect the original counters. If a run
stops early, compare completed entries against `planned_arms`.

- The optional PresentMon client needs the installed Intel PresentMon service,
  SDK and LLVM-MinGW x64 compiler. It reads the selected PID and retains
  only measurements inside the overlay clock interval for analysis. Multiple
  active swap chains, incomplete intervals or less than 80% coverage suppress
  game results. Source intervals remain separate. Game FPS counts presents,
  including dropped frames.
- Native sampling uses Windows EnergyMeter or an available HWiNFO shared
  memory feed. A dash means no qualified reading. Gross mJ per fresh
  correction counts a two-pass pair once. When energy is available,
  `gross_mj_per_distinct` also includes exact re-decodes in its denominator.
  A fully cached or bypass run has no fresh-correction denominator.
- Check actual duty frames before drawing conclusions about a power mode.
  The guard can revert to BURST on a relative slowdown inside the budget.

### Reading the paired results

The native sampler reads [Windows battery state](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-system_battery_state)
once per second during measurement. It accepts a negative discharge rate
only on battery, while discharging and without charging. Battery power
covers the whole laptop, including the display. The diagnostic leaves it
blank on AC. No additional battery polling runs in the live render loop.

The JSON includes native samples, qualified window watts even in bypass,
and changes from bypass within each round. Subtraction requires matching
power providers, AC state and resolution. Frame-time comparisons require
the same game PID. A negative power difference can reflect route variation
or meter noise. Each energy figure uses one rail. Never sum battery, system,
SoC and NPU readings.

### Kingdom Come performance check

To measure gameplay separately from the [still comparisons](https://github.com/Wildbiftek/HexEn#photo-finish), start a borderless session, close the tray overlay and stand at a fixed viewpoint. Warm up the scene, then repeat the same camera path during each 60-second interval. This example uses stock Preset B at the 640 grid. The stills record the grid and pass count only.

```powershell
.\HexEn.ps1 --qnn-session --title "Kingdom Come: Deliverance II" --preset 1x_640 --seconds 60 --rounds 2 --arms bypass sync
```

Keep the display resolution, game settings, frame cap and power source fixed. Compare game presents per second and the 95th percentile interval between game presents in both rounds. Report fresh corrections per second separately. Include the change in SoC watts relative to bypass only when both runs have valid readings from the same provider. Leave missing measurements blank. Capture intervals and the FPS digits in a still cannot establish the game's performance cost.

### X2 Elite Extreme replay check

Two seven-second rounds on B384 sustained about 60 fresh corrections per
second across all three Sync settings. No correction exceeded the 16.67 ms
processing budget. The deadline-only runs recorded p95 correction ages of
11.19 and 11.77 ms. Their duty counts were 420/420 and 39/421. With
reprojection, those ages were 11.86 and 11.74 ms and the counts were 0/421
and 103/420. Both reprojection runs fell back to BURST. The forced BURST
control recorded 10.89 and 11.42 ms. No sensor met the energy requirements.
A live game and a working power source are still needed to measure gaming
impact and energy per correction.

## Compare two full QNN bundles

Run a local paired replay before choosing between two compiled bundles. Choose the same family, preset, set of frames and thread count. The command below assumes the control and candidate are still at their original paths. After installation, use the printed backup directory for the control and the installed model for the candidate.

~~~powershell
.\HexEn.ps1 --qnn-session --config models\dlss5_presetb_unified --compare-config results\qnn_ladders\b512 --frames-list results\npu_main\unique.txt --preset 1x_512 --arms sync_deadline_60 --seconds 15 --rounds 2
~~~

Use an even number of rounds. Each pair runs in opposite order on the next round. Every completed arm gets a checkpoint. Both context hashes appear in the JSON report. The Markdown table reports median candidate minus control changes. Power differences require a matching sensor and power source. This test uses local frames without game or display timing.

## Measuring correction age

Close the tray, open a borderless game, then run the following from an interactive PowerShell window. Replace the title with a unique substring of the game window. Use a repeatable route with camera pans and abrupt cuts. The runner alternates the order on the second round and writes a Markdown table and JSON under `results/qnn_sessions`.

~~~powershell
.\HexEn.ps1 --qnn-session --title "Returnal" --preset 1x_512 --arms sync_deadline_60 async_uncapped async_reproject --seconds 30 --rounds 2
~~~

- **Age** starts when the host begins processing the edit's input and ends when the overlay's present call returns. Repeated use of an older correction increases its age.
- **Capture lead** measures the time before host processing. [Windows Graphics Capture](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.direct3d11captureframe.systemrelativetime) provides compositor time. [Desktop Duplication](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/ns-dxgi1_2-dxgi_outdupl_frame_info) provides the last desktop update time. Both use the performance counter clock.
- **Source age** adds the matching lead to each correction's age before computing p95. Async keeps the source stamp with the published edit, even if newer frames arrive. Check the timestamped sample count. Missing, future and discontinuous timestamps, pointer-only desktop updates and direct replays supply no capture lead. No measurement here includes display scanout.
- **Suppressed** counts successful presentations where the guard withheld an old edit. Compare the count, p99 age and fresh corrections per second together. Frequent suppression on normal movement warrants turning the option off.

## Work per fresh correction

The session table reports two timing measures even when the power columns are empty. Graph ms/fresh sums wall time inside unified QNN graph calls, including waits, and divides by accepted fresh corrections. CPU ms/fresh divides process CPU time across all threads by the same count. Cached display updates do not inflate the denominator. All graph calls count, including both passes and results that never reach the display. These are costs per delivered update. Neither measure gives device utilization or joules. Compare runs on the same model, grid, cadence and scene.

## Measuring energy in a game

Add the two measurement flags to the normal launcher. With the desired game running, start a timed session from the project root.

```powershell
.\HexEn.ps1 --sdk-htp --sync --threads 8 --title "Returnal" --no-prefs --preset 2x_320 --measure-energy --session-log results\game-energy.json --session-seconds 90
```

`--measure-energy` starts a separate Windows counter sampler only for the requested run. In `correction_energy.rails`, `gross_mj_per_fresh` is the sampled mean rail power times the elapsed interval, divided by fresh corrections and converted to mJ. The SoC and system rails include other workloads. Do not add overlapping rails. For battery comparisons keep screen brightness, AC state, route, quality, frame cap and other load fixed.

An accepted display update with a new network execution counts once, including two-pass corrections and partial reuse. Duplicate presents, a pure cached re-decode, busy or occluded presents do not count. See `overall.fresh_corrections` and compare against `counters.npu_calls` and `counters.reused_first_only`. The energy result stays empty when fresh corrections are absent, fewer than three valid samples exist, samples cover under 80% of the interval, a gap exceeds three seconds, the clock jumps or a rail is unavailable. Missing readings do not establish zero consumption.

For an alternating comparison, repeat a matching in-game route through the following four runs. The first arm forces BURST. The second requests a 60 Hz deadline. The order reverses in round two.

```powershell
.\.venv\Scripts\python.exe -m scripts.benchmark_sustained_session --title "Returnal" --sdk-htp --preset 2x_320 --threads 8 --seconds 90 --arms sync sync_deadline_60 --rounds 2 --out-dir results\paired-game
```

Compare `correction_age_p95_ms`, fresh corrections per second and energy together. `game_frame_p95_ms` measures observed source intervals. Headless replays measure replay pacing. Use a game frame-time trace to confirm actual renderer performance. For direct headless input, replace `--title "Returnal"` with `--frames-list PATH` pointing at a text list of 2880x1800 BGRA frames. This uses two seconds of warmup and no synthetic pan.
