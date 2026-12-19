# Half+ and selective neural motion

Use **Insert → Capture → Neural rate → Half+** in a manual Async
session with Local motion enabled and Foveated NR off. Quality remains
the default. Half+ targets a fresh enhancement for every two distinct
captures. The intervening image comes from the game. HexEn moves the
previous lighting correction to follow the current source.

* Fixed half rate is still available with `--effect-rate half`. Half+
  uses `--effect-rate adaptive-half`. It requests fresh work after a
  cut, large guide change or failed alignment. If the worker already
  needs almost two capture periods it can take the newest input instead
  of idling. Cadence counts capture timestamps, so a redraw cannot
  advance the clock. A fresh offer does not guarantee a completed result.
* **Prediction** estimates a lighting trend from two real corrections.
  It is optional. **Tiles** refines motion and works independently of
  Prediction in Half+. A [supported V81 session](SNAPDRAGON_COMPATIBILITY.md)
  needs a [local motion bundle](R14_FRAME_GENERATION.md#reproduce-from-a-source-checkout).
  Loading it enables Tiles initially. Toggle it under Capture in Half+,
  Adaptive with Prediction, or Sync frame generation. The regular
  native path remains available without that bundle. These are session
  controls. No network download or training occurs in the player.
* The CPU ranks unresolved locations using source
  disagreement before feature packing. Verified pans, near-perfect
  matches and high-error occlusions can bypass it. The display thread
  packs at most 512 candidates into a single sparse batch. It maps
  each neural estimate back to its original tile and verifies it on separate
  pixels. The CPU match stays valid when a request fails or expires.
  Whole-frame interpolation also retains stationary-pixel protection.
* In Half+ only a skipped capture can request this extra work. The
  primary enhancement has priority. The result deadline stays at
  900 µs after feature packing. Two consecutive expirations skip one
  eligible attempt, then up to two after further misses. An on-time
  result or a gap over 250 ms clears the penalty. This protection
  reduces requests under pressure. It does not extend the frame budget.

## Clair Obscur

Local X2 Elite Extreme, Adreno X2-90 driver 32.0.181.0 and Hexagon V81
driver 30.0.230.10000. Six focused ten-second runs used 2880 × 1800
borderless HDR, Window WGC, opaque DXGI, Hybrid, Preset B 320 → 384,
Local motion and Prediction. Each arm ran once in each direction of
the sequence. An interrupted warm-up was excluded. No game images were saved.

| Path | Game submits/s | Overlay displayed/s | Fresh corrections/s | Deferred / mapped |
|---|---:|---:|---:|---:|
| Previous fixed half | 25.35 | 24.53 | 9.71 | 148 / 352 |
| Half+ native | 24.39 | 23.82 | 11.66 | 95 / 341 |
| Half+ with V81 tiles | 24.76 | 24.49 | 11.54 | 112 / 348 |

Rates are means of two runs. Counts sum both runs. All six observation
windows reported zero dropped overlay submissions. Source rates varied.
Half+ offered more work than fixed half in this scene. These counters do
not establish a game FPS gain, lower power or a visual improvement.

Of 37,632 tile positions examined, the two selective runs packed 16,755.
51 of 112 requests delivered in time and 61 expired. The independent
check accepted 1,603 tile corrections. Late batches never replaced
native estimates. The repeated-miss pause and the in-panel Tiles switch
were added after these measurements.

## Synthetic validation

On a generated 60 Hz DX11 target, Half+ offered 201 of 395 mapped frames
and deferred 194. With the repeated-miss pause enabled, 137 optional
attempts yielded to primary inference. Of 52 executed requests, 45
delivered and seven expired. One eligible attempt was skipped by the
pause. These workloads differ from the game, so the delivery rates do
not isolate the pause's effect.

Four additional 60 Hz runs on the final build alternated Prediction off,
on, on and off. Both paths accepted neural tiles. Fresh corrections
ranged from 29.42 to 29.86 per second with zero overlay gaps over 50 ms.
The worker needed enough time that Half+ offered 372–427 inputs per
451–455 captures. This is why the half-rate target is not a power cap.
The 95th percentile correction age was 89.82–90.21 ms. Source timestamps
covered only 5–10% of eligible frames, too few to infer display latency.
The DX11 summary now reports timestamp coverage alongside source age.

Separate generated midpoint and fixed-rate effect replays used two
texture seeds and known reference images. In standalone fractional pans,
mean RGB error across the two seeds fell from 2.162 to 2.041 on the
0–255 scale. Lighting-scene error increased slightly from 0.869 to
0.870. Fixed half-rate effect errors differed by less than 0.007 in all
four comparisons. Keep refinement optional. A lower source matching
error does not guarantee better relighting.

## Repeat the checks

Use the same local motion directory as in the [motion setup](R14_FRAME_GENERATION.md#reproduce-from-a-source-checkout).
Supply the previous build for the fixed-half control. The live runner
requires a focused window and checks the capture and presentation path.

```powershell
.\.venv\Scripts\python.exe -B -m scripts.run_universal_overlay --async --no-auto-preset --local-motion --effect-rate adaptive-half --htp-motion $motion
.\.venv\Scripts\python.exe -B -m scripts.bench_motion_htp $motion --seeds 11 29
.\.venv\Scripts\python.exe -B -m scripts.pace_dx11 --preset 2x_320_384 --scene half-refresh --hdr auto --htp-motion $motion --compositors adaptive-half-htp adaptive-half-warp-htp
.\.venv\Scripts\python.exe -B -m scripts.pace_motion_game --pid $gamePid --baseline $before --motion $motion --effect adaptive-half --seconds 10 --arms old-native native after after native old-native
```
