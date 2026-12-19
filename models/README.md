# `models/` — User-Onboarded Hexagon V81 Bundles (Gitignored)

**Upgrading to Pit Crew.** With the old player closed, copy each complete
bundle into this folder. Start the new player and confirm the preset list.
The optional Hybrid path uses an existing 320 → 384 pair. A shorter
bundle without that pair can still use the standard compositor.

This directory holds **your locally compiled Hexagon V81 DLSS 5 bundles** generated from your own copy of NVIDIA's `nvngx_dlssnr.dll`.

- **Zero proprietary weights are tracked in Git**: `.gitignore` ignores everything inside `models/*` except this `README.md`.
- **Automatic live HUD discovery**: Every compiled bundle placed in `models/<bundle_name>/` (containing `context/context.bin`, `session.json`, and `unified_manifest.json`) is automatically discovered at launch as a clickable **Model Family** tab inside the HexEn **`Insert`** control panel (and via `Ctrl+Alt+F5`).

## Reuse an existing bundle

[Foveated NR](../QUICKSTART.md#foveated-nr-experimental) runs one smaller installed 1× graph from the same family in Sync. On a standard five-grid bundle, select 448 to run 384 × 224. There is no separate foveated model to install. See [which grid pairs are available](../docs/BYO_DLSS5_GUIDE.md#choosing-a-bundle-for-foveated-nr) for shorter ladders.

## Onboard Your Own Weights
```powershell
# Interactive file picker (or pass --preset both on 310.9.16+ DLLs for Preset B + Preset A):
.\HexEn.ps1 --onboard

# Or convert directly from CLI:
python -m scripts.convert_dlss5_weights --weights "C:\path\to\nvngx_dlssnr.dll" --preset both
```

See [`docs/BYO_DLSS5_GUIDE.md`](../docs/BYO_DLSS5_GUIDE.md) and [`BUILD_AND_PUBLISHING.md`](../BUILD_AND_PUBLISHING.md) for full details.
