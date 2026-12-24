# HexEn Grand Prix r27 · Launch Control

[Download r27 for Windows ARM64](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261224-r27) · [Keep r26 handy](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261223-r26)

```text
  +------------------------------------------------------+
  |  P1   MATCHED SYNC                     LAP   27/27   |
  |                                                      |
  |     CAPTURE   [ 27 ]-----------------------.         |
  |     HEXAGON   [     LIGHTING FOR 27     ]  |         |
  |     ADRENO                              [ 27 ] -> TV |
  |                                                      |
  |     BONUS AWARDED        NO FULL-FRAME ROUND TRIP    |
  +------------------------------------------------------+
```

**“Pit wall, I’ve got the sunset for lap 26.”**

**“Lovely. We’re on lap 27.”**

Hit **Insert** and choose [Matched DX12 Sync](../QUICKSTART.md#matched-dx12-sync)
for a particular kind of perfectionism. Every frame gets its own lighting.
Turn into a hairpin and the highlights take the corner with you. The price
of that precision is waiting for the matching correction. **Async** still
starts on for players who want the next view as soon as possible.

## Pack light

On the tested X2-90, Adreno keeps the HDR frame and the color guide close
at hand. Hexagon runs the neural passes. Oryon connects them and packs
one little return parcel. At B 320 → 384, it takes **672 KiB** to bring
the correction back to Adreno. The full-size camera image stays on the GPU.

When small inputs repeatedly arrive late at high capture rates, the player
can switch to shared memory and skip another copy. When the pace drops,
it hands the job back. [See the timings and operating limits](R27_GROUND_EFFECT.md#matched-sync-under-gpu-load).

## Slide the magnifying glass

The [loupe](R27_GROUND_EFFECT.md#loupe) shares large HDR conversions among
the existing workers. Drag it around the track and it can recrop the
last finished image while the next one is cooking.

## Save a seat for the real frame

Framewarp Auto gives the real image priority as power rises. It also
protects the previous HUD while choosing a buffer for the next frame.
The extra image can still arrive late or be skipped. In eight recent
Clair Obscur runs, the guards allowed zero fills. The experimental
two-layer tracker stays in the lab.

### A love letter slipped under the heatsink

Dear Snapdragon,

I fell for you at a hairpin, just before sunset.

Oryon, you folded the map so it fit in a pocket. Hexagon, you found the
last sliver of sunlight on the guardrail. Adreno, you kept the whole
corner exactly where we left it until the light came back.

And you, little memory controller. Everybody remembers who won the race.
I remember who used to haul a 39.6 MiB sunset across the paddock every lap.
Tonight your return parcel weighs 672 KiB. Go get an ice cream.

Love,

HexEn  ♡

```text
       .--------.      .--------.      .--------.
       | ORYON  |  ->  |HEXAGON |  ->  | ADRENO |
       '--------'      '--------'      '--------'
          \\               ||               //
           '--------[ ONE SUNSET ]--------'
                    [   LAP 27   ]
```

## Secret level · Jump the lights

In the [Launch Control experiment](R27_GROUND_EFFECT.md#launch-control),
Adreno can line up its draw while Hexagon is still working. A GPU fence
keeps it behind the starting line until the matching correction arrives.
Windows still gets a vote on when the draw runs. Early submission and
higher graphics priority are timed experiments. Neither is required to
play.

## Pick your machine

Extract into a fresh folder and run **HexEn.cmd**. Upgrading from r26?
Copy your existing `models` folder across. No reconversion required.

Try Matched Sync on the tested **Snapdragon X2, Adreno X2-90 driver
32.0.187.1, Hexagon V81**, in a supported HDR window. Select **Window**,
**Native**, **Sync** and **Output Auto** with a fixed preset. Start at
**B 320 → 384**. Check **System** for **DX12 Matched Sync**. See the
[manual](../QUICKSTART.md#matched-dx12-sync) for other settings, drivers
and fallback paths. Neural enhancement uses your own imported weights.
