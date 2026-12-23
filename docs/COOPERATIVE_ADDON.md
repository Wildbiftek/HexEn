# HexEn cooperative rendering for DX12 games

This experimental add-on targets **x64 DirectX 12 games that already support ReShade with full add-on support**. The add-on does not require weights, Python or a Vulkan SDK.

**Clair Obscur on Snapdragon X2, Windows ARM64** — avoid the ReShade 6.9.1 integration. The game crashed at launch twice in the ReShade runtime before the log showed HexEn loading. Selecting Off cannot prevent a runtime crash at game startup. Use the external player alone. See the [r24 trial](R24_COOPERATION.md).

## Try it

**Without an add-on**, use Async DX12 Overlap and choose **Capture → DX12 cooperation → Local**, or pass `--cooperative-rendering local`. This only changes when HexEn selects a correction. The following steps apply to the optional game integration.

1. Use a single-player game that permits add-ons. Leave it out of protected or anti-cheat titles. Check the game's rules before installing any add-on.
2. With the game closed, put only `HexEn.addon64` in the game's existing ReShade add-on search directory. Keep its license files with the package. Check **Add-ons** in ReShade for **HexEn Cooperative Rendering**. Tested with [ReShade 6.9.1 with full add-on support](https://reshade.me/#download). The regular edition lacks this API.
3. Select the game window in HexEn. Use **Capture → Lock game** and return to the game. Whole-display capture cannot activate cooperation.
4. In the expanded Capture page, click **DX12 cooperation** to cycle through the modes. Enable the main effect and return focus to the selected game. Look for **Connected** in the control. An inactive game, paused effect, missing add-on or unsupported renderer leaves it waiting.
5. Compare the same scene with cooperation off and on. Check the game's own FPS as well as the apparent age and smoothness of the effect. Return to Off if controls feel slower or the picture becomes less steady.

| Setting | Behavior |
|---|---|
| Off | Default on each launch. No queue pacing. |
| Observe | Count presentations and existing submission groups without adding GPU signals or waiting. |
| Limit | Attempt to keep two observed submissions outstanding. A wait can expire. |
| Adaptive | Use the prior frame's cost to size waits. Skip sparse queues and sample every second submission above twelve groups. |
| Align | Use Adaptive in the game and time the Async Overlap player's selection using the observed submission rate and Hexagon completion estimate. |
| Local | Use only the player's own selection interval and completion estimate in Async Overlap. No game link. |

Align and Local only wait when the previous correction would be repeated and a replacement is already running. The player learns the time from worker pickup through decode, requests at most 3.8 ms of waiting and wakes on publication. Windows can wake the thread late. Three consecutive misses suspend checks for 30 opportunities. The worker still respects the thermal and user rate limits. Neither setting increases inference precision or changes the network. Align with a missing or stale link skips the wait. Choose Local explicitly for standalone use.

To disable, choose Off. To uninstall, close the game and remove only `HexEn.addon64`. No changes to the game executable or registry are required. HexEn does not install ReShade. The add-on can be present but inactive while playing without HexEn.

## Measured tradeoff

In the [synthetic HDR trials](R21_COOPERATIVE_RESULTS.md#completion-timing), Align raised fresh corrections from 35 to 47 per second and reduced p95 age from 81–84 ms to 49 ms. The synthetic renderer ran 1.6% slower. Local gained 10% in a separate trial without ReShade, with little change to age. Total SoC power was similar. These trials used an eight-submission scene and do not predict performance in every game.

## What the integration controls

The add-on follows the presenting direct queue. ReShade reports each list before and after the game's own submission. The add-on coalesces those callbacks into one boundary per observed call on the submitting thread. It signals a private fence after a submission and can wait on the CPU before a later one. It never records, replaces, reorders, or divides game command lists. A game that sends one giant submission cannot reproduce the [producer SDK](https://github.com/Wildbiftek/HexEn/blob/main/docs/R17_COOPERATIVE.md) experiment. Only a participating engine can safely choose new boundaries.

A short, session-local shared memory lease is scoped to the window and its process. It contains a mode, heartbeat and numeric counters. Game surfaces, input and neural weights stay outside this link. Loss of focus or pausing disarms pacing. If the player disappears, the heartbeat expires after 750 ms. A timer expiry resumes normal submission. Windows can schedule the waiting thread later than requested. Wait budgets do not guarantee a deadline. Rendering can still stall because the GPU is shared.

For scripted runs, pass `--cooperative-rendering off|observe|limit|adaptive|align|local` to HexEn. The session log's `cooperative` section records frames, observed calls (groups), signals, waits, expired budgets (timeouts), elapsed wait time in microseconds, idle observations and faults. A budget expiry is distinct from a dropped frame. Local never opens a game link.

## Build from source

Use the repository's LLVM-MinGW cross compiler with its x86_64 target. Obtain the [6.9.1 SDK](https://github.com/crosire/reshade/tree/564c6c1b0c5fe5861ce3adc3ce8573ef9ecd492a) including `include` and `LICENSE.md`. The builder creates a separate ZIP in `results/coop` with an x64 add-on and notices. The ReShade runtime stays outside the ZIP.

```powershell
$py = ".\.venv\Scripts\python.exe"
& $py -m scripts.build_coop_addon --sdk PATH_TO_RESHADE_SOURCE
```

For synthetic tests, add `--fixture --runtime PATH_TO_OFFICIAL_6_9_1_ADDON_SETUP` to that command. The builder reads the x64 runtime from the installer archive, verifies its pinned digest and places it only in the dedicated test directory. It never runs the installer. Use a clean lab directory. The benchmark needs an unobstructed 2880 × 1800 HDR desktop, the local B bundle and the normal source-lab dependencies.

```powershell
& $py -m scripts.async_vulkan
& $py -m scripts.coop_game --policies off limit adaptive --calls 8 --loops 320 --seconds 14
& $py -m scripts.coop_game --policies align adaptive off align-eco --calls 8 --loops 320 --seconds 14
& $py -m scripts.coop_game --plain --policies off local --calls 8 --loops 320 --seconds 14
```

The benchmark uses DX12 Overlap in the lab player. A separate x64 program renders 32 vertical strips of a moving HDR scene through the official ReShade runtime. The renderer submits its own groups and has no calls into HexEn. Each paired run reverses the order. Open `comparison.html` in the printed results directory. The benchmark stores numeric data only.

`--plain` skips loading ReShade and checks that neither runtime nor add-on is loaded. The lab suffix `-eco` requests 250 µs of FastRPC polling. A check is a player wait, a hit is a newly available correction and a crossing means the producer submitted at least one signal during that wait. Signals indicate submission, without proving GPU completion. Worker consumption includes warm-up. Fresh/J counts distinct corrections confirmed by display events over the matched power window.
