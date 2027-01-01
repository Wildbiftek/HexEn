<p align="center">
  <img src="docs/images/hexen_logo.png" alt="HexEn · Hexagon Neural Visual Enhancer" width="840" />
</p>

<p align="center">
  <strong>Windows 11 on Arm &nbsp; · &nbsp; Snapdragon X2 (Hexagon V81) &amp; Snapdragon X Preview (Hexagon V73)</strong>
</p>

<p align="center">
  <a href="https://github.com/Wildbiftek/HexEn/releases/latest"><img src="docs/images/download.svg" width="368" alt="Download latest release for Windows ARM64" /></a>
</p>

<p align="center">
  <a href="#photo-finish">In-game comparisons</a> &nbsp; · &nbsp;
  <a href="QUICKSTART.md">Player manual</a> &nbsp; · &nbsp;
  <a href="QUICKSTART.md#foveated-nr-experimental">Foveated NR</a> &nbsp; · &nbsp;
  <a href="docs/BYO_DLSS5_GUIDE.md">Weight import</a> &nbsp; · &nbsp;
  <a href="docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md">Benchmarks</a> &nbsp; · &nbsp;
  <a href="BUILD_AND_PUBLISHING.md">Build from source</a>
</p>

# HexEn · Player 3 has entered the race

**HexEn adds neural lighting and detail to the game you're already playing on Snapdragon X2.** Look for the red X in a hexagonal loupe by the Windows clock. That's your ignition switch.

**[RELEASE r42 · SPEED TRAP](docs/R42_RELEASE.md)**

*Post-Draw Vulkan WSI Forensics (`--vk-draw-complete-watch`, `vk_c2s_breakdown`, `vk_minimal_present_probe`) Proving Hypothesis B (`+8.6 ms` KCD II / `+3.6 ms` UE5 WSI Present Tax After `0.10–0.14 ms` `drawDoneSem`), Pure Vulkan Foveated Throughput Fix (`13.1 → 20.97/s`, `+5.95/s`), Vulkan `7/7 PRIMARY IMPROVED` Over DX12 in UE5 `1x_512`, DX12 `8×8` `3/3` Picture Gate Confirmation, and the r43 Windows Vulkan Swapchain-Bypass Blueprint.*

```text
  // HEXEN GRAND PRIX R42 · SPEED TRAP   [FROZEN ab62804 | 84/84 LIVE AC ARMS VALID | 0 FAULTS]
  ─────────────────────────────────────────────────────────────────────────────────────────────
   SPEED TRAP [HYP B ] ████████████  drawDoneSem 0.10-0.14ms | WSI TAX +8.6ms KCD2 / +3.6ms UE5
   PURE VK    [UE5   ] ████████████  FOV FRESH 13.1 -> 20.97/s (+5.95/s) | BEATS UNI ON FPS/J
   VS DX12    [UE5   ] ████████████  7/7 PRIMARY IMPROVED (+1.30 FPS | -29.0/-30.8ms cAge | -0.02J)
   DX12 8x8   [UE5   ] ████████████  3/3 PICTURE IMPROVED (-3.95pp MOV | -0.06pp STL) | 0 REG
   IDLE GATE  [FULL  ] ████████████  808/808 REPO TESTS | 10/10 HW SUITES | 6/6 VERIFY PASS
  ─────────────────────────────────────────────────────────────────────────────────────────────
   Auto -> DX12 Overlap (8x8 ON) | Vulkan: Late Apex ON + Pure-VK lead fix + r43 bypass blueprint
   New opt-in diagnostics: --vk-draw-complete-watch | vk_c2s_breakdown | vk_minimal_present_probe
```

**r41 taught Vulkan to brake late for the apex. r42 sets radar speed traps at every sector of the track — catching Qualcomm's Windows `vkQueuePresentKHR` WSI tax red-handed past the finish line, unlocking Pure Vulkan's foveated throughput for Android/Linux, and locking in DX12 `8×8` flow across both engines.**

In **r42 · Speed Trap**, we instrumented every stage from capture to scanout across **84 live AC arms (`84/84 VALID`, `0` faults, `0` backoffs)** plus a zero-shader minimal clear+present probe (`21` offline + live cases), frozen on `ab62804`, while keeping **`Auto → DX12 Overlap`** as the Windows default:

- **Post-Draw WSI Speed Trap & r43 Swapchain-Bypass Blueprint (`241a1e8`, `1054768`):**
  Dedicated `drawDoneSem` host watching (`--vk-draw-complete-watch`), `acquire_wait_gpu_ms` timestamps (`0.00 ms`), and `tests/vk_minimal_present_probe.cpp` ruled out hidden draw/tile work (`0.10–0.14 ms`) and proved **Hypothesis B**: Qualcomm's Windows `vkQueuePresentKHR` WSI submits graphics-queue work that waits behind the game for **`+8.6–8.8 ms` (`21–23% > 10 ms`)** in *KCD II* and **`+3.6–3.7 ms` (`5.5–7.5% > 10 ms`)** in *Clair Obscur* (vs DX12's `0.23–0.40 ms`). Authored [R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md](docs/R43_WINDOWS_VULKAN_SWAPCHAIN_BYPASS_PLAN.md) to eliminate this Windows-only tax via zero-copy `IPresentationManager` / opaque DXGI Flip-Model interop while keeping Android/Linux native `VkSwapchainKHR`.
- **Pure Vulkan Foveated Inversion Solved (`6748cb8`) & Vulkan `7/7` UE5 Sweep (`ab62804`):**
  Calibrating `LateApexPolicy`'s Pure Vulkan (`--vk-dx12-input off`) proxy lead lifted `1x_512` foveated from `13.1/s` (r40) / `15.03/s` (`nola`) to **`20.97/s` (`+5.95/s [+3.22, +8.67]` IMPROVED)**, beating Pure Vulkan Uniform on game FPS, `age_p95`, `gap_p99`, and `J/disp`. Shipped Vulkan (`ab62804`) sweeps **`7/7 PRIMARY IMPROVED`** vs DX12 Overlap in *Clair Obscur* `1x_512` (`+1.30` FPS, `+1.13/s` fresh, `-29.0 / -30.8 ms` cAge50/95, `-1.56 ms` gap95, `-0.021` J/disp) and leads game FPS in all 4 modes across both games (honestly rejecting opt-in `--vk-overlap-select-dx12` as default after two-game A/B testing).
- **DX12 `8×8` Repeat Gate Confirmed & Full Idle-GPU Gate (`573acd8`):**
  Repeated *Clair Obscur* DX12 `8×8` vs `16×16` (`var_speed`): **`PICTURE GATE: PASS (3/3 IMPROVED)`** (`bad_all -2.41 pp`, `bad_moving -3.95 pp`, `bad_still -0.062 pp`), `0` regressions, r40's `+1.5 pp` long-gap concern gone (`+0.11 pp`). Passed **`808/808`** idle-GPU repo tests (`skipped=17`), **`10/10`** standalone C++/Adreno suites, **`6/6`** `--verify-*` parity checks, and `verify_project_health`. Full report & sanitized JSONs: [R42_VALIDATION_AND_FINDINGS.md](docs/R42_VALIDATION_AND_FINDINGS.md), [Clair Obscur](docs/benchmarks/r42_clair_summary.json), [KCD II](docs/benchmarks/r42_kcd2_summary.json).

**[DOWNLOAD LATEST · WINDOWS ARM64](https://github.com/Wildbiftek/HexEn/releases/latest)** · [Previous release · r41 Late Apex](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270101-r41)

**[Framewarp Auto](QUICKSTART.md#framewarp-auto)** starts on for eligible HDR and SDR
windows on the tested X2-90 setup, and is also available standalone without
weights via **`HexEn-FrameGen.cmd`** (`--frame-gen-warp` / **`Framewarp · GPU`**).
Press **Insert → Motion → Framewarp** to switch it off.

Extract into a fresh folder and copy your existing `models` folder across.
No Vulkan SDK or game add-on needed.

**DX12 Overlap** lets Hexagon get to work on the next lighting correction while the swap chain is busy. On eligible X2 SDR and HDR windows, **Output Auto** does the shifting for you. Press **Insert → System** to see what's actually running. Click a stage on the [new pipeline panel](docs/R15_PIPELINE.md#walk-a-frame-through-the-panel) to tune it.

**Time attack · Clair Obscur** — In our [six r15 runs](docs/R15_PIPELINE.md#clair-obscur-admission-and-source-starvation), Overlap delivered **23.30 fresh lighting corrections/s** against Adaptive's **18.70**. The slow end of correction age fell from **106 to 56 ms** at the 95th percentile. Game FPS has its own stopwatch. Big display gaps still happen.

**Shift on the fly.** Open **Insert → Quality** on a supported X2 with the full B ladder. **More detail** runs two passes at 320 → 384. **Faster updates** runs one at 448. Check **Diagnostics** to see what a fresh edit costs in millijoules across the whole SoC.

**Choose your machine.** Actually, the cart does that for you. Snapdragon X2 starts on **Preset B 1× 640** with **Async**, **Framewarp Auto**, and **1.35× Boost**. First-generation X gets one **384** pass with **1.75× Boost** for extra punch on a smaller budget. [See the starting grid](docs/SNAPDRAGON_COMPATIBILITY.md). X is a Community Preview.

**Three ways to take the corner**

- **Light up the track.** Start with Quality. [Output Auto](QUICKSTART.md#opaque-dxgi) can put Adreno on reconstruction duty in eligible X2 SDR and HDR windows.
- **Try a powerslide.** [Half+](docs/R14_HALF_PLUS.md) moves the previous lighting with the game between neural updates. In six short *Clair Obscur* runs, native Half+ averaged 11.66 fresh corrections/s versus 9.71 at fixed half rate. The game has its own frame clock.
- **Run a bonus stage without weights.** Open [HexEn-FrameGen.cmd](QUICKSTART.md#standalone-frame-generation) to interpolate whole frames. For enhanced frames, try **Sync frame gen** in Capture. Interpolation adds latency and can leave double edges.

Already driving r14? Bring your model folders along. **No reimport required.**

> [!IMPORTANT]
> **For neural enhancement** · Windows 11 ARM64 on **Snapdragon X2 Elite / Elite Extreme** (Hexagon V81) or **Snapdragon X / X Plus / X Elite** (Hexagon V73 Community Preview), updated Hexagon NPU and Adreno drivers, Python 3.11+ and Qualcomm QAIRT 2.51.40+ (tested with 2.53).
>
> **Bring your own weights for lighting.** You'll need a local `nvngx_dlssnr.dll` you're authorized to obtain, convert and use. HexEn reads it as data. [Import terms](docs/BYO_DLSS5_GUIDE.md#before-you-import) · [Setup and SHA-256 check](QUICKSTART.md#check-the-download)
>
> Pick the **win-arm64.zip** under [release assets](https://github.com/Wildbiftek/HexEn/releases/latest). The executables are **unsigned**. Check the published hash before extracting. Start with a **borderless windowed** game.

Flip open a benchmark magazine. CPU lap times. GPU lap times. Where's the key to the third garage?

On the Snapdragon X2 Elite Extreme, the Hexagon NPU packs [**80 TOPS** of rated INT8 compute](https://www.qualcomm.com/content/dam/qcomm-martech/dm-assets/documents/Snapdragon-X2-Elite-Product-Brief.pdf#page=3). A game can have Adreno screaming down the straight while Hexagon sits in the pits listening to the race on the radio.

**Player 3, you're up.** Adreno draws the game. Hexagon lights a captured frame. Oryon tracks movement. Adreno or Oryon blends the latest correction. One SoC firing on all pistons! They still share memory and a power budget, so the crew watches frame age, heat and watts as closely as the stopwatch.

<p align="center">
  <a href="docs/images/hexen_grand_prix.svg"><img src="docs/images/hexen_grand_prix.svg" alt="HexEn Grand Prix demo disk 01. An ASCII racer heads into a neon sunset. One player, three engines. Press Insert." width="840" /></a>
</p>

One small detail. Tuning a laptop for peak TOPS alone is like building an **F1 car without brakes**. Spectacular down the straight. Terrible at the first hairpin. So we gave Hexagon a [brake pedal](#pit-stop--who-ordered-the-brakes).

## Photo finish

<!-- online-comparisons -->
**Kingdom Come: Deliverance II** · Pick a scene and drag the gold divider to compare the same pixels. The original is on the **left** and HexEn is on the **right**. Each pair uses one 2880 × 1800 frame and a single pass at the 640 setting.

**[Doorway](https://wildbiftek.github.io/HexEn/#doorway) · [Inn courtyard](https://wildbiftek.github.io/HexEn/#courtyard) · [Hans Capon](https://wildbiftek.github.io/HexEn/#hans-capon)**

[![Open the interactive doorway comparison. Two villagers drinking in patchy sunlight, original on the left and HexEn on the right.](docs/images/kcd2-doorway.png)](https://wildbiftek.github.io/HexEn/#doorway)

**A toast in the doorway** · Click the image to open the slider. Watch the light on the plaster and the folds in the white shirt. Try **Original** and **HexEn** for full-frame views, or use the arrow keys to move the divider.

Game imagery from [Kingdom Come: Deliverance II](https://store.steampowered.com/app/1771300/Kingdom_Come_Deliverance_II/), developed by Warhorse Studios and published by Deep Silver. The game artwork belongs to its respective rights holders and is excluded from HexEn's MIT license and portable ZIP.
<!-- /online-comparisons -->

Still frames show changes to lighting and detail. For motion, FPS, frame times and power, [run a matched game test](docs/NPU_DEADLINES.md#matched-qnn-sessions). No live game performance or battery-life claim is based on these shots.

## Stage 1 · Start your engines

1. **Check the machine.** Extract the portable folder and run **Check-System.cmd**. You'll need Windows 11 ARM64, a supported Snapdragon X2 or X Preview system, Python 3.11+ and the Qualcomm QAIRT SDK. We tested with QAIRT 2.53. The portable build includes the native binaries. [Source builds](BUILD_AND_PUBLISHING.md) also need LLVM-MinGW.
2. **Run HexEn-Tray.cmd.** Choose **Yes** when HexEn offers to import. If both presets are available, press **Enter** for **Preset B**. Leave the setup window open while the NPU models compile. This is the long part. Coffee is a reasonable dependency.
3. **Take a lap.** Exit the tray instance with **Ctrl+Alt+F12** and run **HexEn.cmd**. A fresh setup starts with **Async + Quality** and the Preset B settings above. Press **Insert** for controls and **Ctrl+Alt+F8** for Bypass. Prefer a quiet start? Stay with **HexEn-Tray.cmd** and turn the effect on when ready.

If you dismissed setup, look under the **^** beside the clock. **Import weights...** is always in the X's right-click menu. If you've added a second preset to a running overlay, exit and reopen the tray to refresh the model list.

## Stage 2 · Know your controls

**At the wheel.** Follow the arrows on the [pipeline panel](docs/R15_PIPELINE.md#walk-a-frame-through-the-panel). **Diagnostics → All controls** brings back the detailed tabs. Right-click a slider to reset it.

**Your first mission** is to find a torchlit doorway. Open **Split**, stand half in shadow and toggle **Ctrl+Alt+F8**. Watch the light on the stone. Now whip the camera around. Congratulations, you've found the hard part.

| I want to… | Use |
| --- | --- |
| Open or hide the panel | **Insert** |
| Pause or resume enhancement | **Ctrl+Alt+F8** |
| Keep the most-used controls on screen | **Compact** in the panel header or `--compact-panel` |
| Collapse to the status pill and return | **Ctrl+Alt+N** |
| Tune the neural edit or compare settings | **Image** → **Store A** and **Swap A/B** |
| Cycle 16-bit scRGB HDR (Auto / ON / OFF) | **Ctrl+Alt+R** or **Image** → **HDR** |
| Spend more of the neural samples near the center | **Sync** → **1× 448** → **Fovea** → **Foveated NR** |
| Track a moving subject between neural updates | **Async** → **B · 2× 512** → **Fovea** → **First pass · Balanced** + **Local motion** |
| Check the automatic pit crew | [Hybrid GPU setup](QUICKSTART.md#hybrid-gpu) · HDR window and Async **320 → 384** |
| Recover a missing picture | **Capture** or the tray menu → **Retry capture** |
| Stop HexEn entirely | **Ctrl+Alt+F12** |
| Test tray model loading without capture | `.\HexEn.ps1 --check-tray` |
| Check why startup failed | `.\Check-System.cmd --live` |
| Copy succinct diagnostic card (GitHub / forums) | Tray → **Copy diagnostic report** or `.\Check-System.cmd --forum` |

**Image** adjusts lighting, color, fine detail, highlight protection, **16-bit scRGB HDR** (`HDR: Auto` / `ON` / `OFF`, tracking Windows 11 **Use HDR** & SDR white level), **Surface lock** (`Off` / `Balanced` / `Strict`), and **White point** / **Paper white** exposure anchoring (`Off` / `Auto` / `75–135%`) independently. [Try the controls](QUICKSTART.md#tuning-the-picture) with Split on, or see the [Visual Quality & Async Stability report](docs/VISUAL_QUALITY_AND_ASYNC_STABILITY.md) for live Hexagon V81 pan, moving-silhouette, and exposure benchmarks. For a panel that only appears after Alt+Tab, see the [Skyrim and DX11 checks](docs/GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md#skyrim-se-shows-hexen-only-after-alttab).

**Fast pans and hard cuts.** Try [Async alignment](docs/ATTENTION_AND_TEMPORAL.md#async-scene-changes-and-correction-age). When the scene changes, HexEn can show the unmodified frame while the new correction catches up.

**Moving characters and foreground objects.** Async **Tools → [Local motion compensation](docs/ATTENTION_AND_TEMPORAL.md#local-motion-for-async)** is now enabled by default alongside guarded pan recovery, automatic **PRISM x64/x86** cooperative CPU sharing, and thermally aware Hexagon V81 Duty-Cycle/cadence protection.

**Two-pass bonus.** In uncapped Async with local motion or reprojection enabled, HexEn can wait briefly for a newer frame after repeated scene changes. In a [60 Hz B512 replay with frequent cuts](docs/ATTENTION_AND_TEMPORAL.md#two-pass-correction-age), that brought the age of the displayed correction at the 95th percentile down from **68.10 to 51.61 ms**. On a steady pan the automatic setting left timing almost unchanged.

## Bonus lap · Eyes on the apex

**Double lap** · For [two-pass foveation](QUICKSTART.md#two-pass-foveation), try **B · 2× 512** with **First pass · Balanced**. The first pass runs at 384 with 448 sampling density in the center. The second pass stays at 512, so you can use [Async with Local motion](QUICKSTART.md#async-with-local-motion-compensation). For the biggest speedup in our [replay](docs/COMPOSITOR.md#two-pass-sampling), switch to Sync and try **Both · Fast**. Watch the edges as you pan.

Watch the driver ahead. Now watch the fence posts flying past. Which one deserves more of Hexagon's attention?

Press **Insert**, click **Expand** if you're in Compact, turn on **Sync** and pick **B · 1× · 448**. Open **Fovea** and enable **Foveated NR**. The panel should read **1x 448 → 384x224**. HexEn fits the whole scene into the smaller grid, keeping the larger grid's sampling density in the middle. Your game keeps its display resolution.

**Outline** marks the protected rectangle. Use **Preview** to peek at either pass, then return to **Output** to judge the result. The starting rectangle spans 60% of each axis. You can move it to frame a cockpit or a character. It stays where you put it.

**Run a time trial.** Compare against ordinary **B384** for similar cost, then ordinary **B448** for the full-grid reference. In our [prototype replay](docs/COMPOSITOR.md#prototype-measurements), processing took 10.22 ms foveated, 10.17 ms at 384 and 12.22 ms at 448, excluding capture and presentation. Watch the fence again during a pan. If it shimmers, reduce the protected area or return to uniform sampling. [Full controls and fallback rules](QUICKSTART.md#foveated-nr-experimental).

## Stage 3 · Beat the clock

**Start with B384. Try B512 in Sync for a sharper pass.** At 60 Hz you've got 16.67 ms per frame. B384 leaves about 8 ms for capture, blending and presentation. B512 leaves just under 3 ms. Preset A spends more time on a deeper model. The grid sets the neural input size. Your game keeps its display resolution.

**Time trials** on Snapdragon X2 Elite Extreme. Median single-pass NPU times from the [r12 unified ladder](docs/DISTILLED_EXPERIMENTS.md#unified-conversion-and-promotion). Game rendering, capture, composition and Windows presentation take additional time.

| Neural grid | Preset B | Preset A |
| --- | ---: | ---: |
| 320 × 192 | 6.32 ms | 20.79 ms |
| 384 × 224 | 8.73 ms | 28.78 ms |
| 448 × 256 | 10.55 ms | 35.62 ms |
| 512 × 288 | 13.81 ms | 47.19 ms |
| 640 × 360 | 20.68 ms | 76.06 ms |

**Lap charts unlocked.** [Open the timing guide](docs/PERFORMANCE.md) for every 1× and 2× preset. Download the [offline dashboard](docs/PERFORMANCE.html) and open it in a browser to replay the player history, inspect the schedule changes and see which modes beat 30 ms. Open the panel with **Effect** off and take the [inspection glass](QUICKSTART.md#dockable-lens-and-ticker) for a spin. Two neural passes, 1.75× Boost. Tap **Lens** for 1×, 3× or off. Drag the glass free, then double-click to dock it. Hit **Effect** to put your own tune on the big screen. The scrolling pit board keeps score below.

**Photo finish.** We mixed two-row and five-row strips in the B512 decoder. The centered layout beat the previous layout in all six rounds, **14.033 → 13.874 ms** at 1×. All 240 rendered frames matched byte for byte. Fresh stock Preset B unified imports get it automatically. Already built yours? See [how to validate, upgrade or roll back](docs/NPU_STRIP_TUNING.md#validate-a-complete-stock-ladder).

**Time trial · Tune your ride.** Give [the pipeline tuner](docs/PIPELINE_TUNING.md) a moving target and a power meter. It counts fresh corrections, watches the edges for image damage and teaches Auto which settings earn a spot on your machine. No pit crew required.

**Bonus round · Beat the stopwatch.** Async window capture now asks Windows for a 1 ms minimum between updates. In [two short KCD II runs](docs/PIPELINE_TUNING.md#window-capture-timing), calibrated Auto delivered 26 fresh corrections a second, up from 18. The game held around 29 FPS. Pick your [window timing](QUICKSTART.md#window-capture-timing) under **Capture**.

## Pit stop · Who ordered the brakes?

The battery did. HexEn's energy-aware optimizations give the chip three chances to ease off.

1. **Skip a lap.** A menu icon blinks off. Oryon recognizes the earlier scene, checks the neural inputs byte for byte and blends the cached result into the current frame. In an [eight-second B384 replay with controlled repeats](docs/PRESET_B_NPU_KERNELS.md#returning-to-a-repeated-scene), 360 NPU calls delivered **480 updates**. With every frame different, we saved zero calls.
2. **Lift off the throttle.** The [Sync deadline guard](docs/NPU_DEADLINES.md#in-game-controls) starts at full power. With time to spare it can request duty cycling. If timing slips it goes back to BURST. Set **NPU deadline** to your game's actual frame rate.
3. **Let it idle.** The tray starts parked. Opening the panel with **Effect** off fires up the [flame-rimmed glass](QUICKSTART.md#panel-guide). Right-click the glass or hide the panel to pause the preview. After [500 ms without fresh inference](docs/NPU_DEADLINES.md#idle-during-repeated-frames), HexEn can relax the NPU power request and stop polling. It checks the cache before waking Hexagon again.

**Read the fuel gauge.** We track [energy per fresh correction](docs/NPU_DEADLINES.md#measuring-energy-in-a-game) when reliable counters are available. In the centered B512 single-pass replay, NPU energy per correction fell 0.92% while whole-SoC energy per correction rose 4.15%. That's a speed win. Battery life still needs a road test.

## Bonus stage · Pit crew field notes

<details>
<summary><strong>Hidden track</strong> · Dial the pit crew BBS at 2400 baud</summary>

```text
CONNECT 2400                    H E X E N  /  NODE 81

    .    *           .                 +         .
       __  __ _______  __ ______ _   __      *
      / / / // ____/ |/ // ____// | / /   .
  .  / /_/ // __/  |   // __/  /  |/ /        +
    / __  // /___ /   |/ /___ / /|  /    *
   /_/ /_//_____//_/|_/_____//_/ |_/           .
             .        ______         .    /\
     /\    /\      .-========-.    /\    /  \   /\
 ___/  \__/  \____/============\__/  \__/    \_/  \__
___________/_____/      ||      \_____\______________
________/______/  |===========|   \______\___________
     /       /    | H E X E N |     \       \
 ___/______/     .--.__/###\__.--.    \______\_______
  /      /       |//|==[ * ]==|\\|      \       \
 /     /         '--'  /|||\  '--'        \       \

  SYSOP>  who put a race track in the vertical blank?
    V81>  you left me alone for sixteen milliseconds.

NO CARRIER
```

</details>

**Antigravity · Hexagon and the compiler**

Hexagon gets an A+. The compiler gets a B and a request for office hours. On this chip, changing how we arranged the same math could matter more than removing math. The [silicon field report](docs/SNAPDRAGON_X2_EE_SILICON_REVIEW.md) has the receipts.

**Assistant NEON · Oryon**

We brought the fancy vector instructions to the race. Plain old 128-bit NEON went home with the trophy. On a 2880 × 1800 desktop, eight threads handled [Surface Match in 0.67 ms](docs/COMPOSITOR.md) in the paired test. That's a lot of pixels before breakfast.

**Codex · The GGML experiment**

We asked the profiler where the time went. Attention wanted half of it. Even if it worked for free, the rest of the B512 operations still added up to 142 ms on the signed Hexagon backend. [GGML](docs/GGUF_FULL.md#should-ggml-replace-qnn) gets the lab coat. QNN gets the game-night job.

## Under the hood

HexEn uses your local DLSS 5 neural rendering weights in an independent image-space pipeline. It sees the captured image. It doesn't have the game's geometry, depth buffer or motion vectors. It doesn't provide frame generation. Hexagon runs inference in every player mode. Windows capture and presentation use graphics resources. Hybrid also uses Adreno shaders for sampling and reconstruction.

Start with the [field guide](docs/README.md) to find player settings, measurements and lab notebooks.

- [How the CPU compositor works](docs/COMPOSITOR.md) and [how deadlines and idle power work](docs/NPU_DEADLINES.md)
- [Attention modes and visual comparisons](docs/ATTENTION_MODES.md) and [temporal behavior](docs/ATTENTION_AND_TEMPORAL.md)
- [Build and publishing guide](BUILD_AND_PUBLISHING.md), [change log](docs/CHANGELOG.md) and [research notes](docs/research/README.md)

## Join the pit crew

Found a corner where HexEn spins out? [File a bug or suggest a feature](https://github.com/Wildbiftek/HexEn/issues/new/choose). For a faster lap, [bring your timing runs](CONTRIBUTING.md). For a possible security flaw, [report it privately](SECURITY.md).

**Keep DLLs, weights, compiled contexts, game captures and unredacted logs out of issues and pull requests.**

## License and credits

[MIT license](LICENSE) · [Third-party notices](NOTICE)

HexEn is an independent project. NVIDIA, Qualcomm and Microsoft do not sponsor or endorse it. NVIDIA and DLSS are trademarks of NVIDIA Corporation. Qualcomm, Snapdragon, Adreno, Oryon and Hexagon are trademarks of Qualcomm Incorporated. Windows and DirectX are trademarks of Microsoft Corporation.
