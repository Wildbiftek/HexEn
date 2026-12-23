# HexEn Grand Prix r25 · Split Times

**“We made the frame, chief!”**

**“Lovely. Did anybody see it?”**

Welcome to Lap 25. The pit wall has a new rule. You only get the chequered flag when Windows confirms the extra frame made it to the screen.

## Grab the keys

Download **HexEn-Portable-20261223-r25-split-times-win-arm64.zip**, extract it into a fresh folder and run **HexEn.cmd**. Upgrading from [r24 Clean Air](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20261222-r24)? Copy your existing `models` folder across. No reconversion required. First time on the grid? Start with the [player manual](../QUICKSTART.md). The ZIP contains no model weights.

**The portable player keeps DX12 Overlap on eligible windows.** Existing controls and rendering defaults carry over from r24. No Vulkan SDK or game add-on is needed to play. For Clair Obscur on the tested X2-90, leave [DX12 cooperation](R24_COOPERATION.md) off.

## Inside the experimental garage

This lap is for the tinkerers. The ZIP includes the [Vulkan Framewarp lab](R25_FRAMEWARP.md) sources. Running the live experiments requires a separate developer build, Vulkan headers and a compatible Adreno driver. Framewarp has no switch in the portable overlay.

* **Two cars, one stopwatch.** Feed two motion estimators the same three original frames. Track which predictions qualified, finished on time and actually reached the display.
* **Nine spotters on the corner.** When nine neighboring regions agree on a small, exact movement, adaptive matching takes the short route. Wider pans and conflicting motion keep the regional search.
* **A cleaner racing line.** QCOM box filtering feeds both neural grids directly from the captured texture. Bounded Catmull–Rom cut error by 6.4% on a generated slow fractional pan and eliminated overshoot on the HDR edge test.
* **A yellow flag for optical flow.** The probe timed out on Adreno 32.0.187.1. The lab now stops the stress test on a failed fence and accepts `--skip-flow`. Framewarp uses hardware block matching independently.

## The timing tower

[Eight Clair Obscur runs](R25_FRAMEWARP.md#clair-obscur-spatial-trials) on Snapdragon X2 Elite Extreme, Adreno X2-90, 2880 × 1800 HDR. Two runs per configuration with a manual camera pan.

| Vulkan lab configuration | Fresh corrections/s | SoC joules per correction | Confirmed extra displays |
| --- | ---: | ---: | ---: |
| Regional | 13.81 | 3.33 | 3 |
| Adaptive linear | **14.60** | **3.16** | **4** |
| Adaptive + bounded Catmull–Rom | 12.30 | 3.57 | 0 |
| Regional + QCOM box filter | 12.11 | 3.58 | 0 |

Adaptive linear leads the next round of testing. The game also ran 4.3% faster during those trials, and the difference was one extra display. That leaves too little evidence to promise smoother gameplay. Under [generated GPU contention](R25_FRAMEWARP.md#controlled-comparisons), adaptive averaged 18.30 fresh corrections/s at 2.77 J each against 17.67 at 2.83 J for regional. Three display traces were incomplete.

The next corner is a tight one. In the adaptive game runs, the median GPU queue wait was **10.29 ms** for **1.28 ms** of execution. The crew is looking for a gap in traffic.
