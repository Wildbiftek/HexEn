# HexEn Grand Prix r26 · Slipstream

**“Chief, the game’s doing thirty.”**

**“Excellent. The screen’s doing a hundred and twenty. Put a car in the gap.”**

## Pick up your keys

Download **HexEn-Portable-20261223-r26-slipstream-win-arm64.zip** and the matching `.sha256` file. Extract the ZIP into a fresh folder and run **HexEn.cmd**. Upgrading from [r25 Split Times](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261223-r25)? Copy your existing `models` folder across. No reconversion required. First launch? Follow the [player manual](../QUICKSTART.md). The package contains no model weights.

## Four ticks. One overtaking move.

**Framewarp Auto is on by default for the tested DX12 Overlap profile.** At a steady 30 FPS, a 120 Hz screen refreshes four times per game frame. Oryon tracks the pan across fifteen regions, Hexagon handles the lighting and Adreno draws one predicted view halfway to the next frame. The real frame gets first claim on the display. No extra neural pass, game plug-in or Vulkan SDK required.

* **Get on the grid.** Snapdragon X2 with Hexagon V81, Adreno X2-90 driver 32.0.187.1, AC power, 2880 × 1800 HDR, 120 Hz. Use window capture with Preset B 320 → 384, Async Full, Local motion and DX12 Overlap.
* **Watch the flags.** Auto waits for steady motion, display confirmation and room on the GPU. It sits out at 45 W or higher, on missing power data, or if a new real frame arrives. At 60 FPS the tested display could not confirm the real frame in time, so that route stays on Overlap.
* **Call it off.** Open **Insert → Motion → Framewarp** to save Off, or toggle **Framewarp** beside **Local motion** in Compact. Use `--no-framewarp` for a single launch. If text swims or a sudden turn looks uneven, try Off. Predicted views cannot reveal scenery hidden behind an object.

* **Check your mirrors.** Click **Fold lens** in the header (**Fold** in Compact) to stow either size in one click. The glass now redraws as soon as the preview arrives and picks up fine movement between motion samples.

## Timing tower

On a generated 30 FPS pan, two runs per mode in opposite orders gave **30.0 → 57.9 confirmed displays/s**. The median gap halved from 33.3 to 16.7 ms. Energy per displayed image fell from 558 to 310 mJ while total SoC power rose from 16.7 to 17.9 W. Fresh lighting updates held at 30/s. One pass still had a 33 ms gap at the 95th percentile.

That’s the test track. In Clair Obscur on Low with a 30 FPS cap, the game delivered 27.5–28.6 FPS and the SoC drew 46–50 W. Auto sat out every fill. Skyrim SE also hit the power guard. **These games tested fallback. Active prediction still needs a game with power headroom.** See [measurements and limitations](R26_SLIPSTREAM.md#display-forecast), including incomplete traces.

The chequered flag belongs to the frame you actually saw.
