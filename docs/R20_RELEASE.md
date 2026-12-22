# HexEn Grand Prix r20 · Power Band

**One more lap on the same tank.** Hexagon handles the neural lighting.
Adreno applies it to the latest picture. When the lighting data hasn't
changed, the pit crew leaves the upload truck in the garage.

## For players upgrading from Double Clutch

- The pipeline panel has larger text, clearer selection marks and a
  compact **Diagnostics** shortcut. Check estimated whole-SoC energy per
  fresh edit alongside the power rails.
- **Insert → Quality** now offers **More detail** and **Faster updates**
  on eligible X2 Preset B installations with both grids and foveation off.
  Each shortcut selects a manual grid.

- Hybrid GPU now covers eligible SDR and HDR windows on single and paired
  non-tiled grids. Use **Insert → System** to check the active path.
- Start with **Auto**, **Async Quality** and **B 320 → 384** on X2.
  DX12 Overlap stays in charge. For faster updates try **B 448**.
  It delivered about 63 versus 54 fresh corrections/s in separate generated
  HDR tests on X2 Elite Extreme, with higher error against the reference.
- DX11 and Compatible remain available. First-generation Snapdragon X
  stays on the conservative compatibility path.
- Exit the old player, extract to a fresh folder and copy your own model
  bundles into `models`. No reconversion required. Keep the previous folder
  for rollback. The portable includes no model weights or game captures.

## For builders

The [display lab](R20_DISPLAY.md) separates GPU execution from waiting
and tracks how often a test shader actually ran. The [tuner](R20_PROFILE_GUIDED_ENERGY.md)
can compare fresh corrections per joule, interleave bypass measurements
and prioritize new candidates using past results. Duplicate controls no
longer replace the original baseline.

[Cooperative submission](R17_COOPERATIVE.md) requires changes in a host
renderer you control. It cannot reschedule an unrelated game's work.
Four submissions of eight lists each cut p95 display latency in both
synthetic studies, but neither study passed every release check. The
adaptive shader ran in both high-rate game trials and produced older
lighting corrections. The experimental final shader, Vulkan trials and motion warp demo
stay outside Auto. Full compute resolve and forced final draw are now
historical controls. DXC variants are excluded from automatic ranking. No local tuning profile ships in the archive.

See the [manual](../QUICKSTART.md) and [change log](CHANGELOG.md).
