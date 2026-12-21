# HexEn panel and overlay behavior

**r15 Double Clutch.** [The native pipeline panel](R15_PIPELINE.md) is now the enhancement player's front page. Stage selection opens the inspector. System selects the renderer, Diagnostics opens the detailed editors and Insert opens standalone controls. The older tab map below describes the detailed controls.

**Capture tab.** Output Auto selects DX12 Overlap for qualifying HDR Hybrid windows and otherwise checks DX11 composition and presentation separately. Compatible selects the padded CPU path. The live readout distinguishes CPU from Hybrid and exact-size opaque DXGI from padded output. Windows controls hardware plane promotion. Quality is the default. Adaptive and Half+ expose Prediction and the actual update interval. A loaded V81 motion bundle adds a Tiles control in eligible modes. See the [hardware gates](SNAPDRAGON_COMPATIBILITY.md). See [player controls](../QUICKSTART.md#neural-rate-and-prediction).

**When adding modes.** Keep the selectable states, transition logic and short display labels in [presentation_policy.hpp](../native/presentation_policy.hpp). Use the worker's active state in the readout. Exercise the option in the native panel click test, check the output eligibility matrix and update the player manual. Benchmark-only overrides stay out of the normal cycle.

**Player panel.** The full and Compact views own two capture-excluded windows. The [lens and ticker](../QUICKSTART.md#dockable-lens-and-ticker) both hide in mini mode. Each time the panel opens with full-screen enhancement off, the lens starts docked above the controls at 1×. Only the ticker restores its saved visibility. Use `--start-on` to enable full-screen output at launch.

The preview requests a real-time pair at 100% strength and 1.75× Boost. It uses the selected pair or the closest available output width, preferring a smaller output on ties and a uniform pair at a given width. A bundle without a real-time pair keeps its available preset. Turning on full-screen enhancement folds the glass. Opening the lens switches to preview mode.

## Parking the controls

The full and Compact panels can slide past the lower edge of the Windows work area. The title and 26 px grip stay inside it. **Raise** restores the controls and the ticker if it was enabled. Floating the lens lets it travel independently. The mini pill remains fully visible.

The title selects the monitor even when most of the panel extends into another display. The window region clips both drawing and mouse hits at the work area boundary. The ticker stops its timer while parked and resumes when it fits. The native layout test covers negative monitor coordinates, both lens sizes, work area constraints, the actual window region and drag hit testing.

## Lens rendering and verification

At 1× the bottom facet matches the panel width. Both sizes center the entire sheared glass on the panel. The translucent V-cut curves through the six corners. Cool and warm reflections blend continuously across the rim without radial seams. The renderer blends them over each new frame, leaving the center unchanged. Full view uses a 396-pixel edge and Compact uses 284 pixels. The 3× sizes target 1,188 and 852 pixels respectively. The panel reserves space for the ticker and fits the glass to the Windows work area. Floating frees that space and the glass can move independently. Neither size changes image scale. The preview follows the chosen capture target.

HexEn filters the flame texture in premultiplied color and uses continuous distance to all six faces for antialiasing. The renderer caches the filtered flame texture independently of lens size. It writes the final pixels directly into the layered bitmap, blending just the tinted spans in eight-pixel NEON groups with a scalar tail. Opaque center pixels are copied directly. On a new frame the UI compares the aperture rows against the last preview outside the capture lock. Changes elsewhere skip the repaint while the latest frame remains available for dragging. Moving within the same capture target also avoids a window rescan.

The worker publishes a completed surface and posts a frame-ready message. The UI holds a read-only reference until it has the next frame. The worker can reuse a spare allocation while the UI is drawing. The UI keeps the layered bitmap, updates just the aperture and reflections, and supplies the new destination and pixels together. Dragging on a static frame exposes new pixels without another inference. The lens has no polling timer. When the glass misses the capture target, even if the outer rectangle overlaps it, preview capture can park. Folding releases the preview surfaces.

On Snapdragon X2 Elite Extreme, a synthetic 2880 × 1800 drag test compared copying each crop and repainting the entire bitmap with sharing the frame and updating the aperture. Each size used four warm-ups and 64 alternating paired measurements per run. The table reports medians across four runs. All live and cleared pixel buffers matched. The numbers cover CPU rendering only. Capture, NPU work, Windows presentation and input latency are outside this timing.

| Full panel | Surface | Copy median / p95 | Shared median / p95 |
| --- | --- | --- | --- |
| 1× | 666 × 338 | 0.056 / 0.070 ms | 0.020 / 0.029 ms |
| 3× | 1806 × 976 | 0.618 / 0.824 ms | 0.291 / 0.373 ms |

Two more paired tests isolated the changes to the glass. With the same artwork and shared surface, writing each pixel once reduced median 3× redraw time from 0.348 to 0.281 ms. Reusing the filtered texture and limiting shading to the frame cut 3× preparation after a 1× view from 22.09 to 14.28 ms. Each comparison used four runs in alternating order. The full and clipped apertures matched scalar blending pixel for pixel.

In a separate synthetic check, all 64 changes outside the glass skipped redrawing at each size. The exact comparison averaged 0.013 ms at 1× and 0.164 ms at 3×. The first differing row ends the comparison. These are host measurements and do not establish a battery-life change.

[Run the panel checks](../BUILD_AND_PUBLISHING.md#check-the-dockable-lens). The live self-test verifies preview intensity, switching sizes, automatic folding, saved settings and idle behavior. The control panel and ticker are opaque. Only the lens uses per-pixel alpha. The tracking loop skips HexEn’s owner chain and unrelated windows outside the tracked rectangle. Ten repeated checks should require zero stacking repairs in each mode.

## Panel history

Portable r5 includes the preset panel, Compact, Image, Tools, Capture and the status pill. Portable r6 adds [Foveated NR](../QUICKSTART.md#foveated-nr-experimental) in the full panel. Portable r7 adds [two-pass modes and Async with Local motion](../QUICKSTART.md#two-pass-foveation). Portable r8 adds [window timing](../QUICKSTART.md#window-capture-timing), [the pass inspector](../QUICKSTART.md#pass-inspector) and [calibrated Auto](../QUICKSTART.md#calibrated-auto). See [using the controls](../QUICKSTART.md#tuning-the-picture), the [DX11 regression test](GAME_COMPATIBILITY_DLSS45_AND_HOOK_PATTERNS.md#dx11-regression-test) and [CPU results](COMPOSITOR.md#independent-image-controls).

The [original layout study](overlay-preview.html) is an illustrative design proposal. The [source panel](../QUICKSTART.md#panel-guide) has a header model picker and one active tab. Its stable control strip keeps Effect, Sync, Auto and Split above the page content. History controls, held comparisons, semantic controls, automatic per-monitor scaling and advanced sharpening remain design ideas. Store A and Swap A/B currently exchange the four new edit sliders only.

## 1. Diagnose the missing picture

**Skyrim Special Edition, DX11.** Both the panel and effect disappear while the game has focus. The panel becomes visible after Alt+Tab. The standard local preferences requested fullscreen and borderless simultaneously at 2880×1800. The [Skyrim display settings reference](https://stepmodifications.org/wiki/Guide%3ASSE_SkyrimPrefs_INI/Display) says borderless requires windowed mode. First change only the fullscreen request to zero, keep borderless enabled and restart. A mod profile can override the file. Confirm while focused with a split divider and a moving scene. The player reported that switching to borderless windowed mode restored visibility. No instrumented before/after run was recorded.

The game can cover both windows even if HexEn processes every frame. The control panel has its own Win32 drawing path. Local motion and neural inference affect the image alone. In window mode, the foreground check normally **hides** the effect on Alt+Tab, so seeing the panel then does not establish whether the effect was running. The strongest alternate explanations are a higher topmost window, an incorrect capture target or a stalled capture. A shortcut conflict is less likely when the existing panel reappears.

### Evidence and recovery work

| Finding | Native behavior after the change |
| --- | --- |
| The Skyrim warning previously ignored a fullscreen request if the borderless flag was also set. | The title launcher reads the Display section, warns on either fullscreen combination and leaves game files untouched. |
| Hiding the effect or waiting for DComp could bury the panel. | Independent topmost controls, tray recovery, focus status and failed shortcut reporting. |
| A failed monitor fallback left a null WGC signal with an apparently current generation. | Invalidate both attachment keys, clear staging, back off and retry. Item closure wakes the capture thread. Static scenes retain their established session. |
| A target could move between displays without invalidating the captured crop. | A display change invalidates the target. New staging and successful presentation are required before showing the next generation. |
| DXGI could pick another monitor on an adapter mismatch. | Require the requested monitor, preserve acquisition errors and keep duplication opt-in. |
| Attempt history and physical visibility were hard to distinguish. | The Capture page reports current route and timing separately from prior failures. Check visibility with Split while focused. |

A smaller window followed by borderless on the same display is the most useful game-specific check. Repeat with window and monitor WGC, using the same scene and strength. Record focus transitions separately. The Windows self-tests cover the two routes, panel stacking and a return to bypass. They cannot establish game visibility in exclusive fullscreen.

## 2. What to borrow

[OptiScaler features](https://github.com/optiscaler/OptiScaler/blob/master/Features.md) and [configuration](https://github.com/optiscaler/OptiScaler/blob/master/Config.md) describe in-game controls, sharpening, scaling and overrides. [Wilsjo2's controls](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/blob/main/docs/NR-PIPELINE-UI.md) separate preparing the image, evaluating the model, applying the edit and inspecting the result. Its [game tests](https://github.com/wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass/blob/main/docs/NR-UPSTREAM-REVIEW.md) include a D3D11-to-D3D12 bridge on different hardware. They do not demonstrate external overlay support in Skyrim. Reuse the interaction ideas with original code.

| Reference idea | HexEn decision |
| --- | --- |
| OptiScaler live adjustments, presets and scaling | Use the installed ladder and per-game profiles. Show the exact grid and pass order. Keep capture and output at source resolution. Offer a bounded Auto ladder later. |
| OptiScaler contrast and motion-adaptive sharpening | Offer edit detail first. Trial optional edge-limited sharpening separately, using proxy confidence where available. A proxy shift is not an engine motion vector. |
| Wilsjo2 separate edit strengths, highlight and halo control | Split the signed correction into light, color and detail. Reduce brightening near clipping. Add a halo limiter only after testing thin geometry and text. |
| Wilsjo2 evaluate versus apply, comparison and hold | Keep Bypass as stop-work. Add **Show source** for short, warm comparisons and A/B image settings. Keep wipe, loupe, X-Ray and snapshots. Consider a held frame only in a labeled review window with automatic release on focus loss. |
| Wilsjo2 peripheral spatial compression | [Foveated NR](COMPOSITOR.md#foveated-nr) uses a smaller installed grid for single-pass Sync in r6. The [two-pass controls](../QUICKSTART.md#two-pass-foveation) extend r7 with first-pass and both-pass modes. The Fovea tab controls the protected rectangle and inspection views. |
| Wilsjo2 pass inheritance and exposure calibration | Defer per-pass gains until the bridge, exact reuse and temporal invalidation are covered. Defer HDR exposure until capture, processing and presentation preserve HDR. Current BGRA8 can already clip highlights. See [Microsoft capture guidance](https://learn.microsoft.com/en-us/windows/apps/develop/media-authoring-processing/screen-capture) and the [resolution study](OPTISCALER_NR_RESOLUTION.md). |
| Engine overrides and semantic controls | The external path sees the finished picture. Omit pre-HUD placement, depth, jitter, game LOD, frame generation, semantic skin masks and private model parameters. HUD Guard remains a heuristic. |

## 3. Original layout targets

| Surface | Nominal size at 100% scaling | Behavior |
| --- | --- | --- |
| Extended | 396 × 568 | Persistent effect switch, model/preset selection, Sync or Async, four tabs and capture status. Section resets and game pinning. |
| Compact | 284 × 224 | Effect, preset, Sync/Async, Strength, Local motion, Split, Image shortcut and one-line status. Expand to the last tab without changing any setting. |
| Pill | 244 × 28 | Preserve the existing footprint. Effect, short preset, mode or warning and expand. No sliders. |

**Image** — Strength, Boost, Lighting, Color, Detail, Highlight guard, HUD Guard. Show Bilinear versus RGB-JBU with the preset controls. Retain Models, Auto and the Sync deadline in a preset popover. Choose valid entries from the loaded manifest. An active manual choice still suspends Auto.

**Motion** — History blend, camera reprojection, Local motion and an explanation when it is suspended. Distinguish Sync, tiled stills and Async. Display the last measured correction age and skipped cuts when available. A missing sample shows a dash.

**Compare** — Show source, Split, cursor wipe, Loupe, X-Ray, A/B and snapshot. Store only image settings in A/B. Switching A/B never changes the model, capture route or history. Label a hidden edit while inference continues. Bypass and target changes cancel temporary comparison.

**Capture** — Show requested and actual route separately, foreground eligibility, matching window and monitor, last new frame, last successful present and most recent error per attempt. Offer retry, lock to foreground and switch to the containing monitor. Show the same recovery options and last status in the tray, since an invisible overlay cannot diagnose itself. Avoid claiming exclusive mode from size, timeout or shell notification state.

**Interaction** — Keep Insert and Ctrl+Alt+M for visibility. Ctrl+Alt+N toggles the pill and last working layout. Remember layout globally and image settings per pinned app. Map legacy mini mode to Pill and other existing profiles to Extended. Start new profiles with current image defaults and local motion off. Use no-activate windows, scale for per-monitor DPI, clamp to the work area and scroll the tab body if space is limited. Preserve shortcut access when a game captures the mouse.

## 4. Original implementation order and acceptance gates

1. **Visibility and diagnosis.** Add a capture status snapshot to the existing panel hooks and tray. Log transitions only and keep the last error distinct from current success. Include selected backend, monitor, target generation, time to first frame and retry count in session JSON. No frame pixels in diagnostics. Cover the failure cases above before changing capture defaults.
2. **Layout and settings.** Add a layout enum in [the panel](../native/unified_overlay_panel.hpp) and versioned settings in [app profiles](../native/overlay_extras.hpp). Share one immutable snapshot per display tick. Publish slider changes at most once per display frame, persist on release, cancel a drag on profile switch and reset only the selected section. Preserve the current Strength range of 10–100% and Boost cycle. Expose the existing 0–0.85 history blend separately from image adjustments. Commit producer changes on a worker boundary and invalidate affected history.
3. **Edit-only tuning.** In [composition](../native/universal_teacher_engine.hpp), use the already aligned proxy and signed RGB edit. Project the edit onto luma and subtract that component for chroma. Split luma with a small separable blur into broad lighting and the remaining detail. Proposed independent gains are 0–150%, neutral 100%. Highlight guard starts at 0% and rolls off positive edits near source white. Keep source pixels untouched when an edit is rejected. Run before final clamping and [HUD protection](../native/overlay_post_view.hpp), consistently for both compositors and snapshots. Preserve the original fast path when neutral. Treat changes as view-only in the frame key, with zero extra graph calls. Cache derived grids only while the published pair and its alignment remain identical.
4. **Validate before expanding.** Require byte-identical neutral output in both compositors, unchanged inference counts on identical input, unchanged raw split regions and no stale edit after a cut. Test 1×, same-grid 2× and mixed-grid 2×, Sync/Async, HUD text, foliage, faces, bright snow, night scenes and repeated detail. Compare paired B384/B512 2880×1800 replays, measuring median and p95 composition, correction age, CPU and rail power. Proposed gate for active controls is at most 0.25 ms extra p95 composition with eight threads and no loss of fresh corrections beyond run variance. Keep NEON, avoid new GPU work and avoid touching the export graphs. Defer sharpening and other optional passes if the budget fails.
