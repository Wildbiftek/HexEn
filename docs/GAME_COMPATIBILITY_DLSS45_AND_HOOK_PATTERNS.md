# Game Compatibility, DLSS 4.5 Feasibility, and In-Process Hook Patterns on Windows 11 ARM64

**First aid for a missing overlay.** Use borderless windowed mode, lock onto the game window, then check the Capture tab. If the picture returns only after Alt+Tab, start with the standard presenter. [Opaque DXGI](../QUICKSTART.md#opaque-dxgi) requires HDR Window WGC. Selecting DXGI as the capture backend disables that route.

This document records HexEn's engineering findings on three topics:

1. **DirectX 11 / Exclusive Fullscreen game compatibility** (using *Skyrim Special Edition* as a reference case),
2. **DLSS 4.5 (`nvngx_dlss.dll`) onboarding feasibility** and **`PostSR` vs. `PreSR` concatenation ordering** with DLSS 5, and
3. **In-process hook patterns (`ReShade` vs. `OptiScaler`)** adapted to Snapdragon X2 Elite Extreme's `x64`-game <-> `ARM64`-Hexagon V81 architecture.

---

## 1. DirectX 11 & Exclusive Fullscreen Compatibility (e.g., *Skyrim Special Edition*)

### Skyrim SE shows HexEn only after Alt+Tab

If **both** the control panel and enhancement disappear with the game in front, check presentation first. The panel is a separate topmost Win32 window. It does not need an NPU edit to draw. A failed motion estimate alone cannot explain both disappearing. A panel that returns after Alt+Tab is a useful clue, but it does not prove a particular swapchain mode.

1. Close Skyrim. In its launcher, enable **Windowed Mode** and **Borderless**. In the active `SkyrimPrefs.ini` check the two values below. Preserve the existing resolution. [STEP's Skyrim SE display reference](https://stepmodifications.org/wiki/Guide%3ASSE_SkyrimPrefs_INI/Display) documents that the borderless flag only applies in windowed mode.

   ```ini
   [Display]
   bFull Screen=0
   bBorderless=1
   ```

2. Check the game's **active** profile. The ordinary path is `Documents\My Games\Skyrim Special Edition\SkyrimPrefs.ini`. Mod Organizer 2 can use a separate profile INI. An installed SSE Display Tweaks configuration can override display mode. Restart Skyrim and verify the setting survived the launcher. HexEn's `--force-borderless` can remove the window frame from an already windowed target. It does not call [SetFullscreenState](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-setfullscreenstate) on Skyrim's swapchain.
3. Run **one** HexEn instance. Tray startup is paused. Enable the effect with **Ctrl+Alt+F8** if paused. Open the panel via the tray or **Ctrl+Alt+M** if another tool also uses Insert. While the game is focused, **Ctrl+Alt+C** cycles through comparison modes. Look for the split divider as well as the image change. In window-target mode, HexEn intentionally hides the effect when the target loses focus.
4. If still missing, try a smaller ordinary window. If it works there, retest borderless. Change only one variable per run. Windows 11 [Optimizations for windowed games](https://support.microsoft.com/en-us/windows/hardware/display-graphics/optimizations-for-windowed-games-in-windows-11) can change presentation in supported DX10/11 titles. Test both per-app settings, restarting the game between runs. Restore the previous setting if it makes no difference. Prefer running both programs normally.

### Separate the target, capture and presentation paths

Exit the tray before these tests. Run from the project root on the unlocked game desktop. Leave Skyrim running, return focus to the game immediately after starting each command and move the camera. These cases use Sync and a 50% split with saved profiles disabled. Replace monitor 0 if the game is on another display. Logs contain timing and counters. No screenshots are required.

~~~powershell
.\HexEn.ps1 --title "Skyrim" --capture wgc --sync --no-prefs --preset 1x_384 --split 50 --session-log results\skyrim-window.json --session-seconds 30
.\HexEn.ps1 --monitor 0 --capture wgc --sync --no-prefs --preset 1x_384 --split 50 --session-log results\skyrim-monitor.json --session-seconds 30
~~~

| Observation while focused | How to interpret it |
| --- | --- |
| Monitor works, window fails | Check the attached HWND, launcher handoff and foreground gating. Use **Ctrl+Alt+F6** on the game to lock to its foreground window. Press again on that window to use its monitor. |
| Window works, monitor fails | Check monitor selection, desktop capture permission and the display route. Keep window capture for this title. |
| Panel visible, split absent | Check enabled state, target, first frame and any capture error. A pinned app profile can restore bypass. Check the logs below. |
| Both invisible in fullscreen, visible windowed | Keep borderless or windowed. Changing the capture API alone cannot place an external window above an exclusive presentation surface. |
| Only the hotkey fails | Check the tray menu and alternate shortcut. [Global shortcut registration can fail](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-registerhotkey) if already reserved. |
| Motion looks unchanged, split works | Sync suspends local motion. Enable Async and Local motion on a real-time preset, then compare moving objects. |

Read `config.enabled`, `overall.game_frame_intervals` (capture intervals), `counters.npu_calls`, `counters.quiescent_skips`, `overall.overlay_presents_ok` and `overall.fresh_corrections` together. Passive bypass can still record capture timestamps. An unchanged scene can stop inference and presentation. A successful present records a submission, not what was visible on the physical screen. The report aggregates the whole run including any Alt+Tab period. Check console messages for target and attach errors.

**Auto** starts monitor WGC for a monitor target. For a window it tries window WGC, then monitor WGC cropped to the client area if attachment fails or no first frame arrives for about 1.5 seconds. Explicit `--capture wgc` isolates the requested route. Desktop Duplication is opt-in via `--capture dxgi`. Keep it a separate diagnostic because some configurations produce black areas or feedback with the excluded overlay. Stop if the image feeds back. Windows distinguishes [timeout from access loss](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgioutputduplication-acquirenextframe).

**Why the old fullscreen warning is inconclusive.** HexEn creates its own flip-discard composition chain. Microsoft documents that [DXGI_STATUS_OCCLUDED is unavailable for flip-model chains](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-status). A screen-sized client can be windowed, and [Independent Flip can coexist with other desktop content](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model). Neither the window size nor a capture timeout identifies the game's actual presentation mode.

### Capture recovery

The **Capture** page and the tray menu work even when the effect has no frame to show. Retry explicitly, select a route, switch to the containing display or arm a three-second foreground lock. In Compact, click the status line. The last error is historical. The live status describes the current attempt. Route changes are session-only.

A closed WGC item, missing frame signal or failed fallback triggers reattachment. Retries back off from 100 to 1600 ms. After four seconds without a first usable frame, HexEn retries attachment. An established but static source stays attached. Retargeting drops the previous staging state and waits for a new successful present before revealing the effect. DXGI requires the exact target output on the current adapter.

A live session log now has a `capture` object with requested and actual routes, display, generation, retry count, first-frame time, foreground wait, last error and a failed-hotkey bitmask. The self-test labels the DXGI probe separately, including when desktop permissions prevent it from running.

### DX11 regression test

Run from a source checkout on an unlocked interactive desktop with the native compiler, a local B384 bundle and the SDK installed.

~~~powershell
$env:HEXEN_TEST_DX11_BUNDLE = 'models\dlss5_presetb_unified'
.\.venv\Scripts\python.exe -B -m unittest tests.test_dx11_capture -v
~~~

The [DX11 fixture on GitHub](https://github.com/Wildbiftek/HexEn/blob/main/tests/dx11_capture.cpp) creates two separate 960×540 DX11 windows, one decorated legacy discard and one borderless flip-discard. Each runs for a three-second measurement. Both produced 60 successful overlay presents through Window WGC on the X2 Elite Extreme. The fixture uses `--always-visible` to isolate capture and presentation from focus gating. It does not test exclusive fullscreen, physical visibility over a game or a particular Skyrim installation. See [implementation status](OVERLAY_PLAN.md).

---

## 2. DLSS 4.5 (`nvngx_dlss.dll`) Onboarding Feasibility & Concatenation Ordering

### Why DLSS 4.5 Differs Fundamentally from DLSS 5

**DLSS 5 Neural Rendering (`nvngx_dlssnr.dll`)** was uniquely suited for a universal Hexagon V81 post-process enhancer because it is a **resolution-preserving, single-frame `[H, W, 3] -> [H, W, 3]` relighting residual network** with public clean-room architectural specifications (`opendlss-nr`, `DLSSNR-RDNA3`, `dlss5-nr-reverse-engineering`). That enabled `scripts/convert_dlss5_weights.py` to algebraically reshape both Preset B (`114.14M`) and Preset A (`145.76M`) onto Hexagon V81 at `>146 dB` FP32 equivalence.

**DLSS 4.5 2nd-Generation Transformer Super Resolution (`nvngx_dlss.dll`, Presets J / K / L / M)** faces two structural barriers against drop-in overlay onboarding:

1. **5-Buffer In-Engine Temporal Contract**:
   DLSS 4.5 is a temporal multi-frame transformer upscaler requiring **5 internal engine buffers every frame**:
   - Low-resolution **sub-pixel Halton-jittered** linear/HDR color (camera projection matrix jittered inside the renderer),
   - Per-pixel 2D **engine Motion Vectors** (`RG16F`/`RG32F`, including skinned meshes, foliage, and particles — not reliably recoverable from screen-space optical flow),
   - Hardware **Depth buffer** (`D32F`/`D24S8`),
   - Exact **sub-pixel jitter offset `(jx, jy)`**, and
   - **Exposure / camera-cut reset** scalars.

   Post-tonemapped desktop capture provides none of these. Feeding un-jittered screen-captured frames + synthetic optical flow into a temporal SR transformer destroys sub-pixel reconstruction and introduces disocclusion ghosting.

2. **Reverse-Engineering & Hardware Constraints**:
   - While weight payloads inside `nvngx_dlss.dll` (`310.x`) are not cryptographically encrypted, execution plans and weight layouts are tightly bound to compiled NVIDIA Tensor Core cubins and internal NGX descriptors. **No public layer-by-layer mathematical specification** exists yet for DLSS 4.5's Transformer SR graph (`Preset K` / `Preset M`), and stock `nvngx_dlss.dll` cannot run on Adreno or Hexagon because it dispatches proprietary CUDA/PTX kernels.
   - Even with a ported or open SR graph, full-resolution `2880x1800` pixel synthesis far exceeds Hexagon V81's `8 MB` physical VTCM without spatial tiling or Adreno GPU history warping, and GPU <-> NPU multi-buffer synchronization adds pipeline stall risk.

### Practical Options for Temporal Upscaling + HexEn

| Option | Architecture | Reality Check & Effort |
| :--- | :--- | :--- |
| **Option A · In-game XeSS or FSR followed by HexEn** | The game upscales on Adreno using its own motion vectors, depth and jitter. HexEn processes the captured result on Hexagon. | Frame-rate changes depend on the game and upscaler settings. Compare against bypass at the same render and display resolutions. |
| **Option B: Custom / Open Hexagon V81 Temporal SR + In-Engine G-Buffer Hook** | Capture `[Color_low, Depth, MotionVectors, Jitter]` via an OptiScaler-style NGX/Streamline hook and run an open/distilled temporal SR graph on Hexagon V81 chained into DLSS 5. | **Feasible engineering project**, but requires spatial tiling or GPU-side history warping to respect Hexagon V81's `8 MB` VTCM ceiling at `2880x1800`. |
| **Option C: Full Clean-Room Reverse-Engineering of `nvngx_dlss.dll` (`Preset K / M`)** | Decompile `310.x` cubins/NGX blobs to recover exact op topology, activation functions, and tensor swizzles from scratch, *plus* build an in-engine G-buffer hook. | **Multi-week R&D project** — requires solving an open reverse-engineering problem before Hexagon shaping can begin. |

### Concatenation Ordering: Why `PostSR` (`Upscaler -> DLSS 5`) Dominates `PreSR` (`DLSS 5 -> Upscaler`)

| Dimension | `PostSR` (`Temporal SR -> DLSS 5 NR`) — **Recommended** | `PreSR` (`DLSS 5 NR -> Temporal SR`) |
| :--- | :--- | :--- |
| **Sub-pixel camera jitter** | Upscaler de-jitters the frame first, feeding DLSS 5 a clean, stable base image matching its training distribution. | Feeding raw jittered low-res frames into DLSS 5 induces high-frequency shimmer in specular and crevice relighting. |
| **Temporal history stability** | Upscaler sees unmodified renderer radiance, preserving photometric brightness constancy across frames. | DLSS 5 alters local contrast and injects neural specular highlights *before* temporal accumulation, causing the upscaler to reject history and produce halos/blur. |
| **Final detail crispness** | Contact shadows, subsurface scattering, and specular highlights are applied at native display resolution without subsequent upscaler filtering. | Neural relighting is computed on coarse pre-upscale pixels and then stretched/re-filtered by the upscaler. |
| **Performance on Snapdragon X2** | For a fixed neural grid, increasing display resolution keeps the same network input size. Capture and CPU blending still scale with the displayed pixel count. See [resolution measurements](OPTISCALER_NR_RESOLUTION.md). | Running before upscaling would require access to an earlier frame inside the game. |

*(Even in `1x` DLAA mode with no resolution change, `DLAA -> DLSS 5` remains strictly superior so de-jittering and temporal AA execute while motion vectors still match raw renderer radiance.)*

---

## 3. In-Process Hook Patterns on Windows 11 ARM64: ReShade vs. OptiScaler

### The Windows 11 ARM64 Split-Process Architecture (`x64` Game <-> `ARM64` Hexagon V81)

Almost all PC games (including `SkyrimSE.exe`) run as **`x64` processes under Windows 11 Prism emulation**, whereas Qualcomm's `QnnHtp.dll` and FastRPC ION stack (`libcdsprpc.dll`) are **native `ARM64`** and cannot be `LoadLibrary`'d directly into a pure `x64` game process.

To run an in-process hook with Hexagon V81 on Snapdragon X2, split the pipeline across two cooperating processes:

```text
[x64 Game Process (Prism)]                         [Native ARM64 HexEn NPU Daemon]
  dxgi.dll / HexEn.addon64 / OptiScaler bridge  -->  QnnHtp.dll + libcdsprpc.dll (Hexagon V81)
          ^                                                      |
          |  DXGI Shared NT Handle (D3D11_RESOURCE_MISC_SHARED_NTHANDLE)
          +-- or Named Shared Memory (CreateFileMappingW) + Win32 Events (< 0.15 ms IPC)
```

- Our local `llvm-mingw` toolchain already ships both `x86_64-w64-mingw32-clang++` (for the lightweight `x64` in-game hook DLL) and `aarch64-w64-mingw32-clang++` (for the native `ARM64` Hexagon V81 worker).
- IPC latency over shared memory + Win32 events (or shared DXGI NT texture handles) is `< 0.15 ms` per frame.

### Pattern 1: ReShade Pattern (`dxgi.dll` `Present` Proxy or Official `.addon64` ReShade Add-on)

- **Best fit for**: **Item (1) — Skyrim and any DX9 / DX10 / DX11 / DX12 / Vulkan Exclusive Fullscreen single-player game.**
- **How it works**:
  - Hooks `IDXGISwapChain::Present` / `Present1` inside the game process — either as a standalone `x64` `dxgi.dll` proxy or as a compact (~300-line) **ReShade 5/6 Add-on (`HexEn.addon64`)** using ReShade's official `reshade.hpp` `event::present` API (which automatically handles DX9, DX10, DX11, DX12, and Vulkan without writing custom graphics-API vtable hooks).
  - Composites HexEn's DLSS 5 neural residual and interactive `Insert` HUD **directly onto the game's backbuffer before scanout**.
- **What it gains over the external desktop overlay**:
  - Works in **true DX11/DX12 Exclusive Fullscreen** with zero `SkyrimPrefs.ini` edits or DWM dependency.
  - Displays the game's own **current-frame pixels** without WGC capture or DWM copy delay (only blocking Sync gives a same-frame neural edit; in Async mode, the neural edit itself is still at least one game frame old and still requires realignment).
  - Eliminates Windows Graphics Capture (WGC) and the extra DirectComposition swapchain entirely.
  - Optionally exposes the game's **hardware depth buffer** via ReShade's depth-buffer tracking (useful for skybox or post-depth UI masking).
- **Limitation for DLSS 4.5**: `Present`-time hooks only see post-tonemapped Color (+ heuristic Depth), **not** per-object 2D Motion Vectors or sub-pixel camera jitter.

### Pattern 2: OptiScaler Pattern (`nvngx.dll` / `_nvngx.dll` / `sl.interposer.dll` Upscaler Interceptor)

- **Best fit for**: **Item (2) — Temporal upscaling (`XeSS` / `FSR 3.1`) + pre-HUD `PostSR` DLSS 5 integration in NGX/DLSS-capable games.**
- **How it works**:
  - Intercepts `NVSDK_NGX_*_EvaluateFeature`, Streamline (`sl.interposer.dll`), XeSS, or FSR2/3 calls **inside the engine render pipeline before 2D UI/HUD rendering**, where the game provides `[Jittered Color, Depth, 2D Motion Vectors, Jitter, Reset]` and HUDless color.
- **What it can and cannot do on Snapdragon X2**:
  - **Cannot** execute NVIDIA's CUDA-compiled `nvngx_dlss.dll` (DLSS 4.5) directly on Adreno/Hexagon without Option C above.
  - **Can today** translate a game's in-game DLSS settings into **XeSS (DP4a) or FSR 3.1** on Adreno X2-90 using real engine motion vectors, depth, and camera jitter.
  - **Can bridge to HexEn**: An `x64 -> ARM64` Hexagon V81 backend for OptiScaler (following the `OptiScaler-DLSSNR` `PostSR` hook point) lets HexEn run DLSS 5 **pre-HUD** (`0%` crosshair, subtitle, or menu artifacts) and natively inside Exclusive Fullscreen.
  - *(Skyrim note)*: Vanilla *Skyrim Special Edition* has no built-in NGX/DLSS hooks unless paired with *Community Shaders* / *Skyrim Upscaler* (SKSE), so the **ReShade pattern** is simpler and more universal for vanilla Skyrim.

### Deployment Matrix: External Overlay vs. In-Process Hooks

| Mode | Exclusive Fullscreen | Pre-HUD Isolation | Anti-Cheat Safety (EAC / BattlEye / Vanguard) | Target Use Case |
| :--- | :---: | :---: | :---: | :--- |
| **External Desktop Overlay** (`HexEn.ps1` / `WDA_EXCLUDEFROMCAPTURE`) | Borderless Windowed required | Post-HUD (whole frame) | no injection; not verified with any anti-cheat vendor | Universal desktop, video, and multiplayer / anti-cheat titles |
| **ReShade Pattern** (`HexEn.addon64` / `dxgi.dll` proxy) | **Native FSE supported** | Post-HUD (optional depth mask) | Blocked by kernel anti-cheat | Single-player / modded games across DX9-12 & Vulkan (e.g., *Skyrim*) |
| **OptiScaler Pattern** (`nvngx` / Streamline bridge) | **Native FSE supported** | **True Pre-HUD (`PostSR`)** | Blocked by kernel anti-cheat | Single-player games with DLSS/XeSS/FSR2+ hooks (e.g., *Cyberpunk 2077*, *Returnal*, *The Witcher 3*) |
