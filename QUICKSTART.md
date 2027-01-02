<p align="center">
  <img src="docs/images/hexen_logo.png" alt="HexEn — Hexagon Neural Visual Enhancer" width="100%" />
</p>

# HexEn player manual

**Upgrading to [r43 Clear Air](docs/R43_RELEASE.md) from [r42 Speed Trap](docs/R42_RELEASE.md) or any r14+ build?** Extract the portable ZIP into a fresh
folder and copy your existing `models` folder across — **no weight reconversion required**. Fresh Snapdragon X2 installs start on **Preset B · 1× 640**, **Async**, **Output Auto → DX12 Overlap** (with `8×8` still-safe guided flow `--dx12-flow-8x8`, Node-1 async compute short-step motion `--dx12-inline-gpu-step`, and early proxy pickup `--dx12-early-pickup` ON by default), and **[Framewarp Auto](#framewarp-auto)**
(both HDR and 8-bit SDR), with double-clickable **`HexEn.exe`** in the portable root (glowing emerald status rings + tray corner dot when active), DX12 & Vulkan box-area foveation (`--dx12-foveate-area` / `--foveate-area`), and on Windows Vulkan: **zero-copy DXGI Flip-Model presentation (`--vk-win-presenter dxgi`, Default ON; `--vk-win-presenter vkswapchain` / `--no-vk-win-presenter` opt-outs)**, Late Apex deferred latch (`--vk-late-apex deferred`), inline `drawCmd` QCOM GPU short-step motion (`--vk-inline-gpu-step`) with `8×8` guided flow (`--vk-flow-8x8`), adaptive O(1) `pace-before-capture`, and `--vk-dx12-input auto` (`--vk-dx12-input off` for Pure Vulkan). No Vulkan SDK is needed to play. [Motion warp](docs/R16_LATENCY.md) is an offline demo.
The [r25 Adreno framewarp lab](docs/R25_FRAMEWARP.md) now runs **Shadow** and
**Fill** in the live Vulkan test player. Its [variable-cadence modes](docs/R25_FRAMEWARP.md#variable-cadence)
use the last two source intervals and the display clock. Try them on generated HDR motion from a source checkout. The [regional matching comparison](docs/R25_FRAMEWARP.md#predicting-field-demand-and-comparing-identical-frames) tests two matchers on the same frames. These tests require a source checkout and Vulkan toolchain. [Adaptive motion, box filtering and bounded Catmull–Rom](docs/R25_FRAMEWARP.md#adaptive-spatial-matching-and-hdr-reconstruction) are developer trials. The Vulkan trials are separate from DX12 Framewarp Auto.

**DX12 cooperation** starts Off. Local can catch nearly finished corrections in Async DX12 Overlap without a game add-on. Align also needs the [experimental ReShade add-on](docs/COOPERATIVE_ADDON.md). **For Clair Obscur on X2, keep cooperation Off and leave the game installation untouched.** See the [r24 compatibility results](docs/R24_COOPERATION.md).

**Integrating a DX12 renderer?** The [bounded command submission example](docs/R17_COOPERATIVE.md#r21--limit-the-amount-of-work-in-flight) shows how to leave room for HexEn between groups of draws. It runs inside a participating renderer. Only the renderer can divide its own submissions.

**Trying r21 from source?** The [experimental Async Vulkan build](docs/R21_ASYNC_VULKAN.md) works with an eligible HDR window. Use its separate executable with `--no-prefs --async --native --presentation vulkan`. The [independent input test](docs/R21_ASYNC_VULKAN.md#independent-vulkan-input-pickup) uses the early graphics build with `--vk-pickup` at Full rate. Add `--vk-select` to try [late correction selection](docs/R21_ASYNC_VULKAN.md#late-correction-selection-and-adreno-hpm) after the display wait. Check the active renderer in System. The r20 download does not include this path. Keep DX12 Overlap for normal play.

**Press Insert** to see the frame pipeline. Click a stage to edit it. **System** shows the requested and active renderers. Choose **Diagnostics → All controls** for the detailed tabs used throughout this manual. **Pipeline** takes you back. [See the illustrated walkthrough](docs/R15_PIPELINE.md#walk-a-frame-through-the-panel).

**DX12 Overlap is automatic** for [eligible HDR windows](#hybrid-gpu) on X2. It starts the next neural correction while Windows is busy presenting. Use **System → DX11** to compare or **Compatible** for padded CPU output. The new scheduling choice is independent of frame generation and the neural rate.

[Setup](#3-step-setup) · [Panel](#panel-guide) · [Image](#tuning-the-picture) · [Hybrid GPU](#hybrid-gpu) · [Opaque DXGI](#opaque-dxgi) · [Capture](#window-capture-timing) · [Auto](#calibrated-auto) · [Foveated NR](#foveated-nr-experimental) · [Hotkeys](#essential-in-game-hotkeys) · [Troubleshooting](#quick-troubleshooting)

**Frame generation without weights.** [Start standalone](#standalone-frame-generation)
for a whole display or a single window. The portable launcher runs directly without Python or QAIRT in native standalone mode.

**Moving your models?** Exit HexEn with **Ctrl+Alt+F12**. Extract [r43 Clear Air](https://github.com/Wildbiftek/HexEn/releases/tag/portable-20270102-r43) into a fresh writable folder. Copy your existing bundles into its `models` directory. Keep the old folder until the new one starts. No conversion is required for these changes.

**First lap.** Use **`HexEn.exe`** or **HexEn.cmd** for immediate enhancement, or **HexEn-Tray.cmd** to start paused. Start with a borderless game and lock onto its window. Fresh Snapdragon X2 setups default to **Output Auto** (**DX12 Overlap** on eligible windows, **Compatible** otherwise), **Preset B · 1× 640**, **Async**, and **Framewarp Auto**.

**Bring your own weights.** HexEn is independent and ships without NVIDIA DLLs or weights. Use only a local copy you are authorized to obtain, convert and run. [Read the import terms](docs/BYO_DLSS5_GUIDE.md#before-you-import) before setup.

---

## 3-Step Setup

<a id="check-the-download"></a>
### Step 1 — Copy the Folder & Check Your System
Download the Windows ARM64 ZIP and its matching `.sha256` file from the [latest release](https://github.com/Wildbiftek/HexEn/releases/latest). From the download folder, run this PowerShell command with the filename for your release.

```powershell
Get-FileHash -Algorithm SHA256 -LiteralPath .\HexEn-Portable-20270102-r43-clear-air-win-arm64.zip
```

Compare the full hash with the one on the release page. If they differ, stop and [report the mismatch](SECURITY.md). The portable executables are unsigned. Extract the entire ZIP to a writable folder before launching. The portable build includes the prebuilt native executables (`HexEn.exe` plus `bin\`) and needs no C++ compiler.

**Prerequisites for neural enhancement**
1. **Windows 11 ARM64** (`24H2` / build `26100+` recommended) on **Snapdragon X2 Elite / X2 Elite Extreme** (Hexagon V81, `30.0.230.10000+` NPU & `32.0.181.0+` Adreno drivers) — or **Snapdragon X (1st-Gen X1 Elite / X1 Plus, Hexagon V73 — Community Preview)** with Qualcomm NPU driver `30.0.140.0+`.
2. **Python 3.11 or newer** (3.12+ recommended). The launcher can create a local `.venv\` and install `numpy`, `Pillow` and `scipy` on first use. Package downloads require internet access.
3. **Qualcomm AI Runtime SDK** (QAIRT 2.51.40 minimum, 2.53.0.261127 recommended). Install to `C:\Qualcomm\AIStack\QAIRT\<version>`, set `QAIRT_SDK_ROOT` or put the extracted SDK in `<HexEn>\qairt\<version>\`.

Double-click **`Check-System.cmd`** (or run `.\HexEn.ps1 --check`) to verify every driver, runtime, and package — any missing or outdated item prints a direct official download link.

> **Snapdragon X (1st-Gen X1 Elite / X1 Plus / X1-26-100, Hexagon V73) Community Preview**: HexEn automatically detects `Hexagon V73` (via DriverStore or CPU brand), binds the matching QAIRT `hexagon-v73` skeleton + Windows catalog, disables V73-unsupported `DLBC` while keeping `W4-MSE` ViT weights, clamps VTCM safely with `4 MiB` fallback, falls back to RAW FastRPC buffers on partitioned graphs if ION is unavailable, scales default worker threads for 8–12 core CPUs, and defaults to 45-TOPS-friendly `1x_384` (Preset B) / `1x_320` (Preset A) in Async mode. Start with `.\HexEn.ps1 --onboard "C:\path\to\nvngx_dlssnr.dll" --preset preset-b --profile fast`. If any error occurs, HexEn warns gracefully and writes a sanitized 12-line diagnostic card to `results\diagnostics\hexen_community_report.md` (with 1-click clipboard copy in GUI/Tray); you can also generate one anytime via **Tray → Copy diagnostic report** or `.\Check-System.cmd --forum`!

**If HexEn exits during startup**, run `.\Check-System.cmd --live` from the source or portable root. It opens and closes the HTP device in a separate process without using weights. It also checks Windows NPU and SoC power counters. Missing counters cause a warning. Use `--json` for a machine-readable report.

If the check fails at `deviceCreate`, compare the Windows driver path with the catalog-backed V81 library from the installed QAIRT SDK.

~~~powershell
.\Check-System.cmd --live --sdk-htp
.\HexEn.cmd --sdk-htp --sync --threads 8
~~~

The launcher prefers the matching SDK runtime when available and respects an existing `ADSP_LIBRARY_PATH`. Use `--sdk-htp` to require the SDK runtime for that launch. This requires the matching `libQnnHtpV81Skel.so` and `libqnnhtpv81.cat` from the SDK.

After onboarding, add `--bundle-dir models\dlss5_presetb_unified` to either live check to run a synthetic inference and verify idle relaxation and restoration. This also works without desktop capture. If the live check succeeds but the overlay self-test reports zero captured frames, check the desktop session separately.


---

### Step 2 - Import weights from the tray

1. Double-click **HexEn-Tray.cmd**. On first run, choose **Yes** to open the file picker. To come back later, right-click the red X in the hexagonal loupe near the clock and choose **Import weights...**. Check the hidden icons menu if the X isn't visible.
2. Select your own **nvngx_dlssnr.dll** or a ZIP containing it. The wizard checks which presets are available. When both are offered, press **Enter** for Preset B, choose **2** for A or **3** for both.
3. Keep the setup console open until compilation finishes. HexEn stages each new preset separately and keeps existing model folders intact. A first-time import starts the tray paused. If you added another model to an already running overlay, exit and reopen the tray to pick it.

Canceling the picker leaves the X available. Use **Onboard-DLSS5.cmd** for advanced options such as the Studio 4K still-image profiles.

**Prefer the command line?**
```powershell
# Convert BOTH Preset B and Preset A (full 5-res 12-preset parity ladders) from a 310.9.16+ DLL:
.\HexEn.ps1 --onboard "C:\path\to\nvngx_dlssnr.dll" --preset both

# Or build Studio 4K (3840x2160) Still-Image Reference bundles for both Preset B & Preset A:
.\HexEn.ps1 --onboard "C:\path\to\nvngx_dlssnr.dll" --preset both --profile ref4k

# Or fastest Preset B 3-resolution ladder (~9 min compile):
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights --weights "C:\path\to\nvngx_dlssnr.dll" --preset preset-b --profile fast
```
*(Optional: add `--calib-dir "C:\path\to\game_screenshots"` to mix your own screenshots into calibration. Full CLI reference in [`docs/BYO_DLSS5_GUIDE.md`](docs/BYO_DLSS5_GUIDE.md).)*

---

### Step 3 - Launch and play

Set your game to borderless windowed mode, then launch **`HexEn.exe`** or **`HexEn.cmd`** (or `.\HexEn.ps1`). HexEn immediately opens the control panel and enables full-screen neural enhancement on Monitor 0 with a dramatic, playable default:

| Fresh setup | Preset B | Preset A if used at startup | Boost | Output |
|---|---|---|---|---|
| Snapdragon X2 | 640, one pass | 384, one pass | 1.35× | Auto (DX12 Overlap + Framewarp Auto) |
| Snapdragon X (Preview) | 384, one pass | 320, one pass | 1.75× | Compatible |

Both start at 100% strength with **Async**, **Quality**, **Local motion** and **HUD Guard** on (plus **Framewarp Auto** on supported X2 windows). The stronger single-pass Boost on X changes the lighting mix without a second neural pass. X defaults are a starting point pending hardware validation. Saved settings and explicit choices take precedence. Custom bundles without 640 fall back to their own default. See the [profile checks](docs/SNAPDRAGON_COMPATIBILITY.md).

- **Automatic PRISM `x64`/`x86` detection + Thermal SoC Guard** (automatically engages lock-free cooperative CPU sharing when an emulated game is active and runs Hexagon V81 Duty-Cycle / 60 Hz / 45 Hz thermal pacing under sustained load)

Press **Insert** (or **Ctrl+Alt+M**) to hide or show the control panel during gameplay, **Ctrl+Alt+G** to move the pointer onto it, **Ctrl+Alt+F8** to toggle Bypass, and **Ctrl+Alt+C** to cycle Split / Cursor Wipe / Neural Loupe. To pick a specific game window at launch, run `.\HexEn.ps1 --pick`.

<a id="tray-mode"></a>
## Quiet tray mode

Both normal interactive launches and quiet tray
launches put an X in the notification area. Look under **Show hidden icons**
or press **Insert** to reopen the controls. Launching again reveals the
existing player. Exit with **Ctrl+Alt+F12** before starting with different
command-line settings. Timed benchmark sessions run separately.

To start quietly in the notification area with the panel hidden and the effect paused until you enable it, double-click **`HexEn-Tray.cmd`** or run:

~~~powershell
.\HexEn.ps1 --tray --threads 8
~~~

Click the tray X or press **Insert** to open the panel (opening the panel while **Effect** is off previews two-pass enhancement through the hexagonal lens). Press **Ctrl+Alt+F8** for full-screen enhancement. If HexEn was already running during an update, press **Ctrl+Alt+F12** once and reopen it to load the new binary.

To test the same model loader without opening a window or capturing the desktop,
run `.\HexEn.ps1 --check-tray`. A successful check reports the model, preset
count and a true ready flag. A clean installation prompts for local weights in
the tray. If you see `QNN=14001`, check the V81 library and its Windows catalog
in the selected SDK. A custom ADSP_LIBRARY_PATH takes priority when present.

Double-click **HexEn.exe** directly (included in the portable folder or built locally with `.\HexEn.ps1 --build-tray`) or **HexEn-Tray.cmd** to start quietly in the notification area. The console executable in `bin` also starts in tray mode when opened directly.

- Tray startup loads the selected model once and starts with enhancement paused. Click the tray icon or press **Insert** for controls. When multiple families are installed, switch with the model name at the top of the panel (**Models** in r8). Use **Image** to tune the picture, **Tools** for motion and comparisons, and **Capture** for recovery.
- Press **Ctrl+Alt+F8** to toggle the full-screen effect. Click **Compact** for fewer controls. **Ctrl+Alt+N** collapses either layout to the status pill and brings it back. Closing the panel hides it. Choose **Exit HexEn** or press **Ctrl+Alt+F12** to stop the worker.
- Launching tray mode again opens the existing panel. This does not install a Windows service or enable login startup. Use a normal unlocked desktop with Windows Explorer running.
- Foreground launches (**HexEn.exe**, **HexEn.cmd**, `.\HexEn.ps1`) open the panel with full-screen enhancement **ON** using the startup settings above. Tray launches (**HexEn-Tray.cmd**, `.\HexEn.ps1 --tray`) start **paused** until you press **Ctrl+Alt+F8** or pass `.\HexEn.ps1 --tray --start-on`. Saved app profiles restore image settings without overriding a paused tray start. Timed benchmark runs keep their automatic start.

## Completing Preset A

With a local five-resolution stock Preset A bundle and local 2880 by 1800 BGRA frame list, run `.\HexEn.ps1 --finish-preseta --install` in a PowerShell window that can remain open for the entire build. Supply `--frames-list <file>` if your clips are elsewhere. Each completed bundle can be reused. QNN cannot resume inside an incomplete bundle. The command checks U16 outputs, renders, timings and fingerprints, then preserves the previous model folders under `results/preseta_ladder`. Omit `--install` to stage and validate only.

## Measure the QNN overlay

Start the game, leave its window visible and run this from the project folder.
Replace Returnal with a unique part of the window title.

```powershell
.\HexEn.ps1 --qnn-session --title "Returnal"
```

The [session runner](docs/NPU_DEADLINES.md#matched-qnn-sessions) uses Preset B
384, eight threads and two rounds in reverse order. It writes a local summary
after each run and flags unavailable sensors. Exit any existing overlay first.

## NPU efficiency

The overlay skips repeated inference when the complete input grids match.
Temporal processing still runs. New Preset B W4 conversions also use shorter
attention strips at 320 and fixed 800 µs polling for `2x_320`. Older bundles
remain usable. See [NPU measurements and comparison flags](docs/PRESET_B_NPU_KERNELS.md).

**NPU deadline defaults to 60 Hz** on real-time Sync presets. Press
**Insert** and open **Tools** (the main panel in r8) to toggle it or click the rate to match the game's source FPS.
This sets a processing budget without capping FPS. Async and tiled presets
suspend the guard. Use `.\HexEn.ps1 --npu-deadline-hz 90` for a 90 Hz source
or `.\HexEn.ps1 --sync --no-npu-deadline` to keep BURST during active frames.
See [timing and limitations](docs/NPU_DEADLINES.md).

**Neural history** mixes a previous image into the neural input. Leave it off for a baseline.
Try **Preset A → 1×384**, open **Insert → Tools**, and check **Neural history**.
Start at **25%**. Click the checkbox again to compare the same scene without history.
The four percentages set the history mix independently of overall Strength.
Changing the mix while the checkbox is clear preselects it for next time.

Both Sync and Async support history on real-time presets. It starts off for each
model family and remembers your choice for A and B separately, including pinned
game settings. In Compact, **History** toggles the same setting. **History map**
temporarily replaces live performance with a view of accepted and rejected regions.
Click **Performance** to return. Watch for shimmer on B and trails on moving edges,
especially with two passes. See [measurements and lab controls](docs/NEURAL_HISTORY.md).

**If a game stutters**, stay in **Async** (clear **Sync**). Async enables **Local motion**, **Temporal reprojection**, **Surface lock: Balanced**, automatic **PRISM `x64`/`x86` `Share CPU`**, and **Thermal SoC Guard** by default so the enhancement stays anchored without stalling game frames. You can also try a single pass (`1x_384`). The Async player skips repeated captures without waiting up to 35 ms for a settling correction, while keeping a late result available when motion stops. If you prefer the previous settling behavior, pass `--settle-repeats` for one session.

**Override a game's saved Sync mode** by starting HexEn with `--async` or `--sync`. Exit any existing player first. The flag applies across game changes for that session. Other profile settings still load. Changing an unrelated control preserves the saved mode. Choose **Sync** in the panel or press **Ctrl+Alt+S** to end the override and save the mode you picked. Omit both flags on the next launch to follow saved settings.

### Framewarp Auto

**Insert → Motion → Framewarp** switches between Auto and Off. In Compact, use the **Framewarp** button beside **Local motion**. Auto looks for an unused refresh between two regularly spaced game frames. It predicts a small camera move and redraws the latest enhanced image once. The game and Hexagon still run at their original rates. Off is saved across launches. Use `--no-framewarp` or `--framewarp-auto` to override the saved choice for one launch.

The initial Auto profile targets the Adreno X2-90 with driver 32.0.187.1 and Hexagon V81 on AC power. Use **Window** capture, Windows HDR, 2880 × 1800, 120 Hz, B 320 → 384, Async Full, Local motion and DX12 Overlap. Only steady 30 FPS motion qualifies. A prediction can bring visible updates close to 60 per second. The player skips fills on missing power or timing data, at 45 W or higher, or when a new source or a busy GPU takes priority. Monitor capture, Sync and the standalone player retain their own behavior.

In r27, Auto changes how it schedules the extra image when whole-chip power reaches 30 W. It gives the real frame two refreshes, starts the prediction while waiting for Windows to confirm that frame, and skips the prediction if the GPU misses its deadline. Ordinary timing resumes below 26 W. The switch is automatic. Windows can still display a submitted prediction late.

**Paused at 45 W SoC limit** means the power reading covers the whole chip, including the game. **Paused by thermal guard** can persist while the chip cools. Both messages apply only to the extra Framewarp image. Real frames and the selected neural effect continue. If power stays high, try the game's own frame cap and a less demanding scene before testing again.

If text moves with the background or a turn looks uneven, switch Framewarp off. This mode estimates camera motion from the picture and cannot see newly exposed details. See the [timing and quality checks](docs/R26_SLIPSTREAM.md#display-forecast).

### Stall-aware refresh

**Stall-aware refresh** starts on. Open **Insert → Capture** and use the checkbox above **Retry capture**. The setting is saved across games. It pauses in Sync and DXGI. In Async with Windows Graphics Capture, if the next copy is still pending after 36 ms, HexEn can update the lighting on the last available frame. This cannot advance game motion.

When the presentation queue is full, the default Async player now gives Windows 2 ms to make space before starting work on the next capture. It checks again before uploading the result. This reduced the longest pauses in [Clair Obscur testing](docs/GAME_PACING.md#overlapping-capture-with-presentation-waits), with a small increase in CPU use. No extra setting is needed.

If a correction is ready and the next capture is already late, HexEn checks again when the [redraw cooldown ends](docs/GAME_PACING.md#avoiding-a-second-40-ms-wait). The player now [accounts for time spent waiting for presentation space separately](docs/GAME_PACING.md#pending-copies-and-redraw-cooldowns), so a slow upload queue has less impact on the next lighting update. A new capture can still wake the player sooner. This is part of Stall-aware refresh and needs no additional control.

In [Clair Obscur](docs/GAME_PACING.md#refresh-during-a-stalled-gpu-copy) the setting reduced long gaps between lighting updates. It used extra CPU time and slightly reduced game FPS. Uncheck it to favor lower overhead. HexEn changes capture settings live and keeps the model loaded.

For a one-session override, exit the existing player first. The following command starts with the setting off. Use `--readback-stall` to force it on instead. Neither switch changes your saved preference.

```powershell
.\HexEn.ps1 --async --no-readback-stall
```

The normal Async WGC setup uses two capture buffers, adaptive readback depth and a two-frame presentation queue. Advanced readback or presentation controls select their own behavior for that launch. Include `--readback-stall` to combine them with stall-aware refresh. For instance, `--readback-stall --readback-refresh-ms 32` shortens the threshold. Leave the capture pool at two buffers with this feature. One trial using a single buffer had substantial stutter.

**r21 source build** · The Async thermal guard learns from completed full corrections. Startup frames, repeated edits and reused first passes no longer lower the baseline. **Warm** and **Hot** describe the governor's response to power and timing signals. They are not temperature readings.

For an experimental smoother cadence on steady, high-rate sources, try `--refresh-lock` with Async DX12 Overlap. For example, run `.\HexEn.ps1 --async --refresh-lock` from the updated source tree. Omit the flag to return to normal. This changes when Hexagon starts, leaves presentation independent and respects the existing rate caps. In the loaded Clair Obscur test the controller stayed idle. See [the 120 Hz and game measurements](docs/R21_REFRESH.md). The r20 download predates this experiment.

**Tools → Share CPU** limits CPU composition to four lock-free work-stealing workers and lowers Async worker priority. HexEn now engages it **automatically whenever a PRISM-emulated `x64`/`x86` game is in the foreground** (and you can also force it globally in **Tools** or via `--share-cpu`). Use `--no-share-cpu` to disable automatic and manual CPU sharing, or `--no-thermal-guard` to disable the SoC thermal duty-cycle governor. See [game pacing measurements](docs/GAME_PACING.md).

```powershell
.\HexEn.ps1 --async --share-cpu
```

The player also accepts `--async --adaptive-share-cpu`. It tries
one fewer CPU helper while composition is comfortably within the frame
budget and adds it back if frames get expensive. Try it for CPU-heavy
games near 60 fps. Leave it off for the standard automatic PRISM policy.

**Local motion compensation** and **Temporal reprojection** are **ON by default** in Async mode (paired with single-pass sub-cell global pan alignment and **Surface lock: Balanced**). They keep enhancement anchored to moving characters and camera pans without extra NPU calls. Switching to Sync or a tiled still preset suspends local motion while preserving your preference. Pass `--no-local-motion` or `--no-temporal-reprojection` to compare without them, or `--sync --temporal-reprojection` to try camera-motion history alignment in Sync. See [Async stability & visual quality](docs/VISUAL_QUALITY_AND_ASYNC_STABILITY.md) and [motion checks](docs/ATTENTION_AND_TEMPORAL.md#local-motion-for-async).

For a compiled global attention variant, run
`.\HexEn.ps1 --sync --threads 8 --attention narrow --preset 1x_384`.
Choose `clipped` for explicit score clipping or `stock` for the original model.
See [building and comparing attention modes](docs/ATTENTION_MODES.md) for
the required bundles, Preset A commands and measured differences.

## Panel guide

The panel keeps the preset selector, **Effect**, **Sync**, **Auto** and **Split** in place while you switch tabs. The five tabs replace the expanding sections in portable r8. Click the model name in the title bar to switch families. Use **Previous** and **Next** for more than five installed models.

| Tab | What you can do |
| --- | --- |
| **Presets** | Choose a single pass, two equal grids, a mixed pair or a tiled still. Adjust overall strength. Choosing a preset turns Auto off. |
| **Image** | Adjust lighting, color, detail, highlights, **Surface lock**, and **White point**. Change boost, filtering or HUD protection. Store and compare tuning. |
| **Fovea** | Choose which pass to compress, move the protected region and inspect either input. |
| **Tools** | Enable Local motion in Async or set the Sync deadline. Inspect edits with X-Ray, save a snapshot or check performance. |
| **Capture** | Choose the window or monitor, adjust capture timing and recover a missing picture. |

### Dockable lens and ticker

Open the panel with **Effect** off to start with the lens docked above the controls. Both sizes center the glass over the panel. The translucent V-shaped bevel catches light around the edges. Click **Fold lens** in the header to put the glass away in one click at either size. Click **Open lens** to bring it back. In Compact these buttons read **Fold** and **Lens**. Use **System → Lens** to cycle **1× → 3× → off → 1×**. The size changes how much scenery you can inspect. A pixel under the glass stays in the same place at both sizes.

| Control | What happens |
| --- | --- |
| **Lens 1×** | The bottom edge follows the panel width. |
| **Lens 3×** | The bottom edge targets three panel widths. HexEn fits the glass to your available work area. |
| **Drag to move** | Move the panel and the docked lens together. |
| **Float** or drag the glass away | Position the lens independently. The controls stay put. |
| **Dock** or drag back just above the controls | Snap the glass back onto the panel. Double-click the glass to switch between docked and floating. |
| Right-click the glass | Hide it immediately from either size. |

**Park the controls.** Drag **DRAG TO MOVE** down to the taskbar. The full or Compact controls slide out of view while the title and grip stay clickable. The ticker hides automatically. Drag back up or click **Raise** to bring everything back. To inspect the very bottom of the picture, drag the glass itself to float it. The mini pill always stays on screen.

The **Lens only** readout shows the preview preset. **Split → Loupe** is a separate cursor-following comparison.

**Lens only** uses 100% strength and 1.75× Boost. It keeps a selected real-time 2× pair. For a 1× choice, HexEn looks for a pair ending at the same resolution and otherwise picks the nearest available output. For example, on the standard ladder 448 previews at 384 and 640 previews at 384 → 640. A custom bundle with no real-time pair keeps its available preset. A preview runs the model on the selected capture while the glass intersects it. Moving only the flames or transparent corners over the target leaves neural work idle. Keep a selected game visible and in focus.

**Effect** or **Ctrl+Alt+F8** enables full-screen enhancement with your own preset, strength and Boost, and folds the glass. Opening the lens during full-screen enhancement switches back to lens-only viewing. To pause both, leave **Effect** off and fold the lens or hide the panel. The next time you open the panel with the full-screen effect off, the lens returns docked at 1×.

**Ticker** toggles the scrolling display and remembers your choice. Hover to pause it, click to skip ahead or right-click to hide it. **Ctrl+Alt+N** hides the lens and ticker in mini mode.

Open the [offline performance dashboard](docs/PERFORMANCE.html) in a browser to compare all 12 presets, the foveation choices, Async motion settings and the separate Studio bundles. [Reading the charts](docs/PERFORMANCE.md).

Right-click a slider to reset its value. Resetting the protected region's width or height also keeps the position within bounds. Hover over a control to see its hint at the bottom. **Pin settings** saves the current game's choices. Capture timing stays global.

**Reading the counters.** Overlay FPS counts successful presentations. **Tools** also shows fresh corrections per second and the percentage of presentations with the neural correction suppressed. A held result may cover multiple frames. A scene cut can leave the source unchanged. Use the separate [game benchmark](docs/PIPELINE_TUNING.md#measure-a-game) for the game's own FPS.

**Power and efficiency.** Press **Insert → Expand → Tools** and look under **Live performance**. Skip Expand if the tabs are already visible. Windows power counters update about once a second while the marquee, Tools or the mini pill is visible. An asterisk marks an HWiNFO reading. The full panel shows estimated active TOPS, NPU updates per second, NPU and SoC watts, and estimated sustained TOPS per NPU watt. Cached Sync redraws add no work. A dash means the current rate or power reading is unavailable or too small. Try `.\HexEn.ps1 --power-info` to check the sensors. The mini pill shows a subset. Compact retains the scrolling strip when Ticker is enabled.

### Optional timing for slower presets

For a steady 60 Hz game, try `.\HexEn.ps1 --async --local-motion --fresh-cadence` from PowerShell if corrections seem to trail the action. The worker can wait briefly for a newer frame. In synthetic 60 Hz tests this cut correction age by about one frame on A 1×384 and B 384 → 640 with first-pass Step at 45%. Both delivered about 29 fresh corrections per second. Omit `--fresh-cadence` to return to automatic timing. This experiment skips calibrated Auto and needs an uncapped NPU. See [the timing comparison](docs/PIPELINE_TUNING.md#async-input-timing).

## Tuning the picture

Press **Insert** and open **Image**. Enable **Split** and drag a slider while watching a bright sky, a face or fine texture. The new adjustments change only the signed neural correction. The original picture stays intact. A green mark shows the neutral setting on the three gain sliders.

| Slider | Default | What changes |
| --- | ---: | --- |
| Lighting | 100% | Broad shading. Lower it if faces or walls look too strongly relit. |
| Color | 100% | Color shifts from enhancement. Try 0% to retain only brightness changes. |
| Detail | 100% | Fine brightness changes. Reduce it if edges shimmer. |
| Highlight guard | 0% | Reduces positive edits near white. Increase it for bright snow or clouds. HUD Guard is separate. |
| HDR | Auto | True 16-bit scRGB HDR (`Auto` / `ON` / `OFF`, hotkey **Ctrl+Alt+R**). In **Auto**, tracks Windows 11 **Use HDR** (`Win+Alt+B`) and **SDR content brightness** live per-monitor without misclassifying Windows 11 ACM SDR/WCG. |
| Surface lock | Balanced | Async anti-detachment edge lock (`Off` / `Balanced` / `Strict`). Suppresses silhouette halos during motion without dulling static scenes. |
| White point | Auto | Exposure/paper-white normalization (`Off` / `Auto` / `75%–135%`). Prevents dark-scene washout and bright-sky saturation clipping. |

Lighting, Color and Detail range from 0 to 150%. Highlight guard ranges from 0 to 100%. **HDR** (`--hdr auto|on|off`, `--hdr-white-nits <80..480>`, **Ctrl+Alt+R**) keeps `1,000–10,000` nit specular highlights and Rec.2020 wide-gamut primaries intact through end-to-end 16-bit `R16G16B16A16_FLOAT` (`scRGB`) capture, ARM64 FP16 NEON composition, and DirectComposition presentation. **Surface lock** (`--surface-lock off|balanced|strict`) and **White point** (`--white-point auto|<0.60..1.60>`) tune Async detachment and exposure balance ([details and benchmarks](docs/VISUAL_QUALITY_AND_ASYNC_STABILITY.md)). **Store A** keeps these values in memory. Change the sliders, then click **Swap A/B** to compare the two sets. **Reset tuning** restores the defaults. Strength, Boost, the model and capture route stay as selected. Preferences save on release. Pin a game's settings to restore its tuning when it becomes active.

**Compact** keeps the effect switch, Sync, preset arrows, Strength, Local motion, Split, History and Capture in a 284×246 panel. Click the preset name to open the ladder. Hover over the capture button for status or click it for recovery. Start directly with `.\HexEn.ps1 --compact-panel`. The separate 244×28 pill still expands with **+**.

**Capture** shows the requested mode, current route, age of the latest frame and present, and last error. Choose **Retry capture** after a stall. **Lock in 3 seconds** gives you time to focus the game. **Whole display** uses the target's monitor. You can also right-click the tray icon for these actions. Try **Auto** first. **DXGI** is an explicit fallback and can produce feedback on some displays.

<a id="hybrid-gpu-experimental-r13-source-builds"></a>
### Neural rate and prediction

Open **Insert → Capture**. Start with **Quality**.
It keeps the latest input available as soon as the neural worker can take
it. If a model takes longer than one game frame, Local motion can reposition
its correction on a newer capture. The fresh/s reading counts corrections,
not game FPS.

**Half+** targets one fresh enhancement every other distinct capture.
HexEn uses Local motion to align the previous correction on the intervening
capture. A cut, large change or failed match requests a fresh update.
When inference takes nearly two capture intervals, HexEn keeps the
latest input available. A 120 ms ceiling limits the gap between offers.
The source game still supplies every base frame.

The **Neural rate** button cycles through **Quality → Adaptive → Half+**.
Use **Adaptive** when power matters. It can reduce
updates during steady motion and increase them after a change. Use manual
Async with Local motion on and Foveated NR off. Look for older lighting on
faces and along moving edges. The status line shows the actual output path
and, in Adaptive, the current update interval.

**Tiles** appears with a [local V81 motion bundle](docs/R14_FRAME_GENERATION.md#reproduce-from-a-source-checkout)
on a supported X2. It toggles selective refinement for Half+, Adaptive
with Prediction, or Sync frame generation. In Half+ it works with Prediction
off. The normal player has no dependency on motion weights.
[Compatibility profiles](docs/SNAPDRAGON_COMPATIBILITY.md) explain driver
and hardware restrictions.

**Prediction** appears only at reduced rates. This experimental option uses
two real corrections to estimate how lighting is changing. Local motion can
also follow a tile through up to six recent source updates when the direct
match fails. These motion estimates come from captured pixels. HexEn has
no access to the game's internal velocity buffer. Leave Prediction off for
the most consistent results. [Neural history](docs/NEURAL_HISTORY.md) acts
before inference, so test it separately. These controls last for the session.
A 2× preset runs two enhancement passes on one image. Adaptive can
reuse an earlier correction on the next real game frame. These settings
control different costs. See [replay and power results](docs/R14_EFFECT_GENERATION.md).

### Standalone frame generation

Right-click the HexEn tray icon and choose **Frame generation only
(primary display)**. HexEn closes the enhancement session and reopens in
standalone mode. Choose **Return to enhancement tray** to go back. If
the first-run importer appears, choose **No** and use the same tray menu.

To start directly with no other player running, double-click
**HexEn-FrameGen.cmd** for the primary display. You can also run
`HexEn.exe --frame-gen-only`. The default bypasses weight import and QNN.
Developers on V81 can opt into [learned motion](docs/R14_FRAME_GENERATION.md#learned-motion-on-v81)
with a locally built motion bundle. Standalone still needs no DLSS weights.
In a source checkout, the launcher uses the usual Python build environment.
The portable launcher runs directly.

Click the tray icon or press **Ctrl+Alt+F8** to pause or resume. Right-click
the icon for Exit or press **Ctrl+Alt+F12**. The standalone tray has no
model controls. Start the target app before selecting a title. A window
target pauses on loss of focus. A monitor target follows the whole desktop.

```powershell
.\HexEn-FrameGen.cmd --active
.\HexEn-FrameGen.cmd --title "Clair Obscur"
.\HexEn-FrameGen.cmd --monitor 0
```

**Active** gives you 2.5 seconds to focus the target. Use windowed or
borderless content that Windows Graphics Capture can see. Protected video
and exclusive fullscreen can be unavailable. Start with a lower frame
rate source on a high refresh display. Midpoints add delay and can produce
double edges. Pause if motion gets worse. No frames are saved.

For an enhanced input, use the regular player and select **Sync frame gen**
below. For lower-rate lighting on the latest originals, use **Async →
Capture → Neural rate → Adaptive → Prediction**. The three routes operate
independently. Do not stack players.

### Sync frame generation

Switch to **Sync** and open **Capture → Sync frame gen**. This separate
session switch defaults to **Off**. The launcher accepts `--sync --sync-frame-gen`.
Return to Async for the Neural rate and Prediction controls.

HexEn estimates one intermediate image between two finished frames on
the CPU. Ordinary and learned motion now check for repeating patterns
and sample fractional pans down to a quarter pixel. Standalone and Sync
also check for camera roll around the screen center. Regions that disagree
with the rotation keep their local motion. This happens automatically.
See the
[game tests and pipeline](docs/R14_MOTION_AND_ACCELERATORS.md). The second frame must finish before the intermediate image can
appear. Expect additional input lag, especially during camera turns.
Try a steady pan, moving characters and small HUD text. Turn it off if
you see doubled edges, uneven movement or a drop in fresh corrections.
The rate counters continue to measure real updates. Generated images
are optional and do not count as extra neural passes.

Frame generation needs the two-slot presentation queue and a capture width
divisible by four. It skips long gaps, likely cuts and unavailable slots.
It stays out of the loupe-only path. See [timing and image tests](docs/R14_FRAME_GENERATION.md).

### Hybrid GPU

**Insert → Quality** offers two manual shortcuts on eligible X2 systems
with both grids visible in Preset B and foveation off. **More detail**
selects 320 → 384 and **Faster updates** selects 448. Both disable
automatic grid selection. Use **Processing grids** for the full installed
ladder. Switch **Automatic quality** back on to restore automatic selection.

**Diagnostics** works from both the compact and expanded panels. The
energy estimate is whole-SoC watts divided by fresh edits per second,
expressed in millijoules. It includes the game and background work.
Compare the same scene on the same power source. **Submit /s** counts
overlay submissions, which can reuse an earlier edit. It is not game FPS.

**System → Auto** selects DX12 Overlap when eligible. In r20, Hybrid also
supports SDR and other non-tiled single and paired grids. To compare with r15, use an HDR
game in a borderless window. Select **Capture → Lock in 3 seconds**, then
focus the game. Choose **Async**, **Native** and **2× 320 → 384**. Keep
Local motion on. Disable Auto preset selection, Foveated NR, split views
and custom tuning for this comparison. Native is the initial choice on a
clean setup. Saved Fast preferences and game profiles are respected.

Adreno samples the two input grids and applies lighting to the latest
capture. The model runs on Hexagon. Unsupported grids, Fast mode and CPU image
tools use Oryon for composition. CPU composition can use the same opaque
output. Stall-aware refresh applies to eligible CPU captures.

### Matched DX12 Sync

In [r27 Launch Control](docs/R27_RELEASE.md), choose **Window** capture, **Native**, **Sync**
and **Output Auto** or **DX12**. Turn off automatic preset selection.
On the tested Adreno X2-90 driver 32.0.187.1 with Hexagon V81 and an
HDR window, **System** shows
**DX12 Matched Sync** when active. The player keeps the original frame
until Hexagon finishes that frame's correction. It never fills a gap
with a predicted frame in this mode.

Both **Preset A** and **Preset B** support these fixed grids.

| Neural passes | Grids |
|---|---|
| Single | 320, 384, 448, 512, 640 |
| Double, same grid | 320, 384, 512 |
| Double, mixed grids | 320 → 384, 384 → 512, 384 → 640, 512 → 640 |

Start with **B 320 → 384** for the configuration tested in Clair Obscur.
Larger presets can take longer than the game frame interval. The Studio
4K tiled reference modes keep their existing path.

On **B 320 → 384**, Adreno can write the small neural inputs directly
to shared memory when inputs repeatedly arrive late at 40 or more
pickups per second. It keeps the original HDR frame and the final color
guide for the blend. The CPU prepares the network inputs, connects the
two passes, stabilizes the result and packs the small correction. Hexagon
still runs the neural network. Other matched presets use a compact GPU
copy for input delivery.

For the tested path, use Native with default image controls,
History off, Frame gen off and no split, foveation or inspection tools.
Other configurations can fall back to CPU Sync. Select **Compatible** to
force CPU composition. A graphics fault can return to CPU temporarily.
A Hexagon fault can show the original game while the model recovers.
[Measurements and recovery tests](docs/R27_GROUND_EFFECT.md#matched-sync-in-the-player)
cover the r27 build. Async remains the startup mode.

### Opaque DXGI

**Output Auto** asks for an exact-size opaque swap chain in eligible
game windows for Async, matched DX12 Sync or Sync frame generation. On r15 use HDR for Hybrid. Windows chooses the actual display plane. HexEn
checks capture exclusion and hides on focus loss. Whole-display capture,
CPU Sync without frame generation and unsupported configurations retain the padded path.
Choose **Output Compatible** for the previous padded CPU route.

Quit the previous player with **Ctrl+Alt+F12** before a command-line test.
Replace the title with part of your game's window title.

```powershell
.\HexEn.cmd --title "Clair Obscur" --preset 2x_320_384 --capture wgc --hdr auto --async --native --local-motion --no-auto-preset --no-prefs
```

Open **System** and look for **DX12 Overlap** with **Hybrid / opaque DXGI**.
Keep stall-aware refresh on. Overlap needs a two-slot opaque swap chain and
working capture exclusion. **DX12** also selects Overlap when eligible.
If a device or presentation failure switches the player to DX11, select
Auto or DX12 again to retry. An explicit DX11 preference remains in force.
Try **1× 448** for **CPU / opaque DXGI**. Add `--presentation compatible`
to compare with the padded route. For a blank screen or feedback, press
**Ctrl+Alt+F8** to bypass or **Ctrl+Alt+F12** to quit.

**Using the r13 download?** Choose **Capture → Hybrid GPU** for padded
Hybrid or add `--opaque-dxgi` to the command above for opaque Hybrid.
[Read the r13 measurements](docs/R13_DISPLAY_LAB.md#opaque-dxgi-candidate).

### Window capture timing

Open **Insert → Capture** and choose a window timing option under the capture route. HexEn remembers the selection across games. The capture status shows the minimum Windows reports when available. A 1 ms minimum lets Windows deliver frames sooner. The game still sets its own pace.

| Window timing | When to use it |
| --- | --- |
| **System** | Leave update timing to Windows. Try this if a game stutters. |
| **Async only** (default) | Request 1 ms for Async windows. A good starting point for high refresh on AC. |
| **Always** | Request 1 ms for both Sync and Async windows. |
| **Adaptive** (experimental) | Use 1 ms in Async. On battery, request 16 ms during sustained high refresh to reduce work. |
| **Eco** (experimental) | Use Adaptive's high-refresh limit on either AC or battery. |

Adaptive and Eco also avoid waiting for another neural pass when a frame repeats. They keep Sync on system timing. Both start fast, then check whether the game is delivering at least 90 updates per second for about 1.5 seconds. When limited, they go back to 1 ms if updates fall below 45 per second or the game pauses. Adaptive returns to 1 ms when plugged in. Battery savings have yet to be measured.

Whole-display capture, monitor fallback and DXGI keep their usual timing. Older Windows versions can decline the interval request. For just one launch use `--wgc-interval system`, `auto`, `1`, `adaptive` or `eco`, respectively.

```powershell
.\HexEn.ps1 --title "NeonAbyss2" --async --wgc-interval adaptive
```

See the [window timing comparison](docs/PIPELINE_TUNING.md#window-capture-timing) for measurements and repeatable commands. Choose **System** to restore r7 window timing.

## Foveated NR (experimental)

**Off by default in portable r9.** HexEn runs a smaller neural grid while keeping the selected grid's sampling density across a rectangle you choose. The edges get fewer samples and still receive enhancement. Your game keeps its full display resolution. The rectangle stays fixed on screen without eye tracking.

### Try it in one lap

1. Press **Insert**. From the pill click **+**, then **Expand** if Compact is active. Turn on **Effect** and **Sync**.
2. Choose **Preset B · 1× · 448** on the preset panel. For a repeatable comparison, leave **Auto** off. Open **Fovea** and check **Foveated NR**.
3. With the game visible and **Step** selected, look for **1x 448 / 384x224 Foveated** in the full panel. The first number is your selection. The second is the grid actually running on Hexagon.
4. Choose **Outline → P1** and **Preview → Pass 1**. Return to **Output** to see the enhanced frame. Pan past grass, railings or text near the edges.

| Fovea control | Default | How to use it |
| --- | --- | --- |
| Foveated NR | Off | Toggle the smaller grid. Turning it off restores the selected preset and clears both inspection views. |
| 1x Grid | Step | Use the next smaller grid or pick a fixed 384 or 320 grid for 448 and 512. |
| Width / Height | 60% each | Set each axis from 20% to 75%. With Step, the default protects 36% of the picture area. Larger rectangles squeeze the edges harder. |
| X offset / Y offset | 0% each | Positive values move right or down. At 60% the range is ±18% of that screen dimension. The range narrows as the rectangle grows. |
| Outline | Off | Mark the protected area for P1, P2 or both in the current view. |
| Preview | Output | Inspect the RGB input of the selected pass at display size. |
| Reset | — | Restore 60% × 60% at the center and clear preview and outline. Keep the enable switch and grid choices. |
| Pin settings | — | Save enablement, grid choices, size and position for the focused game. Preview and outline are temporary and stay out of **Ctrl+Alt+P** snapshots. |

Release a slider to apply the new geometry. HexEn resets history for the new mapping. **Store A / Swap A/B** compares only the four Image sliders. For a foveation comparison, toggle Foveated NR yourself.

### Which grid runs?

Both Preset A and B use these steps on a standard five-grid bundle with **1x Grid → Step** (the default). No model reconversion is needed.

| Selected 1× preset | Grid with Foveated NR active |
| --- | --- |
| 320 | 320 × 192, uniform only |
| 384 | 320 × 192 |
| 448 | 384 × 224 |
| 512 | 448 × 256 |
| 640 | 512 × 288 |

**Fixed grids.** For a lower processing budget, select **A → 1× 448** or **1× 512**, enable **Sync** and **Fovea → Foveated NR**, then choose **1x Grid → 320**. Use **384** to keep more peripheral samples. These choices also work on B. The selected preset sets the center sampling density. The button sets the graph that runs. Other single-pass presets and bundles missing that graph stay uniform until you switch back to **Step** or select a supported combination. The 2× rows are independent.

Width and height are requested percentages. With a fixed grid HexEn limits each axis separately to leave samples for the edges. Check the footer and **Outline → P1** for the actual area. For example, on a 2880 × 1800 display, 512 on 320 with both sliders at 60% protects 51% × 46%. **Reset** restores the center and views while keeping the grid choices. **Pin settings** saves them per game. [Timing and image comparisons](docs/COMPOSITOR.md#fixed-single-pass-grids).

For **1×**, both **Sync** and **Async** support foveation in r39+ (`--async-1x-foveate` is ON by default; pass `--no-async-1x-foveate` to restrict `1×` foveation to Sync; Foveated NR itself remains OFF by default). Tiled 4K presets still suspend foveation, and a shorter ladder can leave it inactive if the next smaller installed `1×` grid does not retain at least 80% of **both** dimensions. Local motion runs in Async only (with the dense **`8×8` still-safe 4-step guided GPU optical flow field** on by default across both Vulkan and DX12 in r40+, plus **Vulkan Async Late Apex** `--vk-late-apex deferred` on by default in r41+ — with r42 Pure Vulkan proxy-lead calibration lifting `--vk-dx12-input off` foveated throughput too — to latch fresh Hexagon V81 corrections inside GPU queue slack; opt out via `--no-vk-late-apex`, `--no-vk-flow-8x8`, `--no-dx12-flow-8x8`, or `--no-flow-step-guided`, or toggle **Direct Drive** live under **Insert → Motion**). Global temporal reprojection pauses when the final grid is compressed.

**Compare at similar cost** by switching between foveated 448 and uniform 384. **Compare at the same selected grid** by toggling foveation at 448. Split shows the original game beside the current effect. If fine edges shimmer, reduce the protected width or height, or turn the feature off. [Measurements and limits](docs/COMPOSITOR.md#foveated-nr).

### Two-pass foveation

Press **Insert**, expand the panel, enable **Effect** and **Sync**, then open **Fovea** and enable **Foveated NR**. The arrows change the selected preset. Click its name to return to the ladder. Choose **B · 2× 512** on the full ladder and start with **2x First pass → Balanced**. Hover over a choice to preview its grids.

**1x only** is the default. It keeps all 2× presets uniform, including profiles saved in r6. The two rows below it are mutually exclusive. Choose one button. **2x First pass** keeps the second input uniform. **2x Both** compresses both inputs. The footer shows the actual grid widths and the density each pass targets in the center. The numbers describe sampling, not how much detail the model will recover.

| Choice at 2× 512 | Running grids | Center density | What to watch |
| --- | --- | --- | --- |
| 1x only | 512 → 512 | 512 → 512 | Full uniform reference |
| First pass · Step | 448 → 512 | 512 → 512 | One step down on the first pass |
| First pass · Balanced | 384 → 512 | 448 → 512 | Compare with ordinary 384 → 512 at similar cost |
| First pass · Dense | 384 → 512 | 512 → 512 | Stronger squeeze. Both center dimensions must be at most 65%. |
| Both · Step | 448 → 448 | 512 → 512 | One step down on each pass |
| Both · Mixed | 384 → 448 | 448 → 512 | Try this for a faster second pass |
| Both · Fast | 384 → 384 | 448 → 448 | Lowest processing time here, with more visible changes |

On the standard ladder, **2× 384**, **384 → 512** and **384 → 640** support Step in both rows. **512 → 640** supports all six choices. Chains starting at 320 stay uniform. Shorter ladders may have fewer options. Dimmed buttons indicate unavailable choices. Changing to an incompatible preset temporarily restores uniform sampling.

Use the [pass inspector](#pass-inspector) to compare the two inputs. **Reset** keeps your chosen mode. **Pin settings** saves it for the game. To see the effect of foveation alone at 384 → 512, compare Balanced at 2× 512 with the ordinary 384 → 512 preset and **1x only**. On Preset A, try the ordinary mixed preset first. [Replay measurements](docs/COMPOSITOR.md#two-pass-sampling).

### Async with Local Motion Compensation

To keep updating the display while the NPU works, try **Preset B · 2× 512** with **Auto** off.

1. Press **Insert** and expand the panel. Open **Fovea**, turn on **Effect** and clear **Sync**.
2. Check **Foveated NR**, choose **Balanced** in the **2x First pass** row and check **Local motion compensation**. This is the same switch as in Tools.
3. Look for **Async + motion** and **384>512** in the footer. The first pass protects 448 center density. The second pass and motion matching use the ordinary 512 grid. Choose **Preview → Output** before judging motion.
4. Pan past a moving character against a textured background. Toggle Local motion to compare alignment. To compare sampling at similar cost, try ordinary **384 → 512** with **1x only**, keeping Local motion on.

For fast motion, start with **Preset B**. In a 120 Hz synthetic pan test, A Balanced skipped the correction on about 29% of display ticks because the source had moved too far. B Balanced skipped none.

**1× and 2× foveation in Async (r39+):** On `1×` presets — including the default **`1x_640`** — **1× Grid → Step** (`640×360 → 512×288`, cutting NPU time `22.1 → 14.5 ms` while keeping full `640` center density) and **`640+`** (`800×450` effective center on the native `640` filter) work directly in Async from **Insert → Quality → Foveation** (pass `--no-async-1x-foveate` to restore Sync-only `1×` foveation). On `2×` presets, **Step**, **Balanced** and **Dense** compress pass 1 while keeping pass 2 uniform; both-pass modes (`Both`/`Mixed`/`Fast`) pause in Async and resume in Sync. Local motion is independent of foveation and pauses in Sync. **Pin settings** saves the choices. [Equal-grid study](docs/COMPOSITOR.md#equal-grid-fidelity-study) · [Motion measurements](docs/ATTENTION_AND_TEMPORAL.md#async-first-pass-foveation)

## Pass inspector

In **Fovea**, use **Preview → Output / Pass 1 / Pass 2**. Output is the final picture. Pass 1 shows the packed RGB image entering the first pass. Pass 2 shows the RGB image after applying the first correction, just before the second neural pass. A uniform second input is still worth inspecting. In Async the two images travel with the same completed correction. Pause the scene to compare a particular moment.

**Outline → P1** marks the protected region in cyan. **P2** marks it in amber when the second pass is also compressed. **Both** alternates colors on shared edges. The outlines follow the image currently on screen, so a packed input can show a larger rectangle than Output. Choose **Output** and **Off** before measuring performance. These views are temporary and stay out of snapshots.

## Calibrated Auto

Want Auto to use measurements from your machine? Use the [pipeline tuner](docs/PIPELINE_TUNING.md) to measure and install a local profile. It runs a synthetic moving scene through your own model. No changes are made to the model or the saved game profile.

After restarting, match the tested settings and press **Ctrl+Alt+A** to enable Auto. **Auto: CAL** in the top row (under **Tools** in r8) means the measured preset and sampling layout are active. **Auto: ON** means the ordinary governor is running. Turn Auto off to recover your manual sampling settings. If you change the sampling geometry while **Auto: CAL** is active, Auto switches off. An optional [faster fallback](docs/PIPELINE_TUNING.md#add-an-overload-fallback) can lower the second-pass resolution under load.

## Essential In-Game Hotkeys

| Hotkey | Action |
| :--- | :--- |
| **`Insert`** / **`Ctrl+Alt+M`** | Show / Hide floating Control Panel *(click without losing game focus)* |
| **`Ctrl+Alt+G`** | Move the pointer to the visible panel or mini-pill without clicking or taking focus. The shortcut is released when hidden and respects games that confine the pointer. |
| **`Ctrl+Alt+N`** | Collapse / Expand compact **Corner Mini-Pill** (`244×28`) |
| **`Ctrl+Alt+F5`** | Hot-swap live between **Preset B ↔ Preset A ↔ User `models\*` Bundles** |
| **`Ctrl+Alt+F6`** | Lock to the foreground game window. Press again on that window to capture its monitor. |
| **`Ctrl+Alt+PgUp` / `PgDn`** | Step UP / DOWN through all `1×` and `2×` resolution presets (`0.0 ms` switch) |
| **`Ctrl+Alt+2`** | Quick toggle between **`1×` ↔ `2×`** pass look |
| **`Ctrl+Alt+C`** | Cycle **Split-Screen / Cursor Wipe / Neural Loupe** |
| **`Ctrl+Alt+D`** | Cycle **Neural X-Ray** (`OFF → 4× Signed Delta → Contact-AO / Bounce Heatmap`) |
| **`Ctrl+Alt+P`** | Save lossless matched **`_raw` / `_enhanced` / `_split` PNG trio** (`results\snapshots\`) |
| **`Ctrl+Alt+H`** | Toggle **Highlight / White HUD Text Protection** |
| **`Ctrl+Alt+A`** | Toggle **Auto-Cadence Preset Governor** |
| **`Ctrl+Alt+R`** | Cycle **True 16-bit scRGB HDR** (`Auto` tracks Windows HDR live → `ON` → `OFF`) |
| **`Ctrl+Alt+S`** | Switch between Sync and Async. Local motion needs Async. First-pass 2× foveation works in either mode. |
| **`Ctrl+Alt+F8`** | Toggle the full-screen effect. In r9, fold **Lens** or hide the panel as well for idle bypass |
| **`Ctrl+Alt+F9` / `F10`** | Strength `-10%` / `+10%` *(saved in `overlay_prefs.json`)* |
| **`Ctrl+Alt+F11`** | Cycle Boost (`1.00× / 1.35× / 1.75× / 0.75×`) |
| **`Ctrl+Alt+F12`** | Exit HexEn cleanly |

---

## Quick Troubleshooting

- **No Fovea tab** — Exit the old tray process with **Ctrl+Alt+F12**, run **HexEn-Tray.cmd** from the extracted portable folder and expand the full panel. Portable r5 has no Fovea tab and r6 only supports 1×.
- **Foveated NR is checked but inactive** — Check the Foveation status card and enable Effect. For both-pass `2×` modes (`Both`/`Mixed`/`Fast`) enable Sync; for `1×` presets (`Step`/`640+`) or `2×` first-pass modes, both Async and Sync work. If the picture looks squeezed, select **Preview → Output**.

- **HexEn appears only after Alt+Tab in Skyrim SE** — Enable both **Windowed Mode** and **Borderless** in the game launcher, then restart Skyrim. Check `bFull Screen=0` and `bBorderless=1` in the active profile. HexEn's `--force-borderless` only restyles a window. See the [DX11 capture and visibility checks](docs/GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md#skyrim-se-shows-hexen-only-after-alttab).
- **Hotkeys don't trigger while a game is focused**: If the game runs as Administrator, right-click `HexEn.cmd` → **Run as administrator** so Windows UIPI lets global hotkeys and overlays interact with the elevated window.
- **`QnnHtp.dll` / QAIRT SDK not found**: Install QAIRT `2.53.0+` into `C:\Qualcomm\AIStack\QAIRT\<ver>`, set `QAIRT_SDK_ROOT`, or drop the extracted QAIRT folder into `<HexEn>\qairt\<ver>\`.
- **Want to use an AI coding agent with HexEn?** Point your agent at **[`AGENTS.md`](AGENTS.md)** in this folder — it contains the full non-interactive CLI contracts, JSON schemas, silicon invariants, and verification commands.
