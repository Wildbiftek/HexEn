# Join the HexEn pit crew

For r13 display reports, include the Capture tab label, game mode,
resolution, HDR state and whether the symptom follows Alt+Tab. Distinguish
game frames, overlay submissions and fresh edits. Share aggregate numbers
and steps to reproduce. Keep raw traces, images and local model files private.

You can improve the manual, reproduce a bug or test a timing change. Documentation and synthetic tests are welcome even if you don't have a Snapdragon machine.

## Pick a lane

- **Something broke?** Search [existing issues](https://github.com/Wildbiftek/HexEn/issues) and use the [issue chooser](https://github.com/Wildbiftek/HexEn/issues/new/choose). For capture problems, mention borderless versus exclusive fullscreen and whether the overlay appears after Alt+Tab.
- **Found a security issue?** Follow [SECURITY.md](SECURITY.md) before posting any details.
- **Sending a patch?** Start a branch from `main`, keep the change focused and explain how another person can check it. Link related issues and list any tests you couldn't run.

## Keep private files local

Use code and materials you have permission to contribute. Preserve attribution and add any required third-party notices. See [LICENSE](LICENSE), [NOTICE](NOTICE) and the [weight import terms](docs/BYO_DLSS5_GUIDE.md#before-you-import).

Keep DLLs, model files, exported tensors, compiled contexts, game captures and personal paths out of Git, issues and pull requests. Use generated inputs for fixtures. Keep local outputs in `results/` and installed bundles in `models/`. Review the actual diff even when Git ignores the originals.

## Run the checks

From the repository root in PowerShell, use Python 3.11 or newer. Skip environment creation if you already have a working `.venv`.

```powershell
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt
.\.venv\Scripts\python.exe -B -m unittest discover -s tests -v
git diff --check
git diff --cached --check
git status --short --untracked-files=all
```

Some tests skip when local models, hardware or optional research tools are unavailable. On a configured Windows ARM64 machine, run the [project health and publication checks](BUILD_AND_PUBLISHING.md#52-manual-dry-run-inspection-of-what-git-would-publish) after staging. For startup changes, try `.\HexEn.ps1 --check-tray` both with a local model and in a fresh portable folder. The empty folder should request a weight import.

## Make a performance result reproducible

For [Foveated NR](QUICKSTART.md#foveated-nr-experimental), include both the selected and working grids, center dimensions and offsets. Compare against uniform sampling at each grid. Turn off both inspection views before timing.

Keep neural inference on Hexagon and pixel composition on Oryon NEON. Review the [hardware and numerical constraints](AGENTS.md) before changing graph layouts, precision or capture. Use the [full-ladder checks](docs/NPU_STRIP_TUNING.md#validate-a-complete-stock-ladder) for proposals to change stock schedules.

Compare the baseline and candidate on the same device, scene and power source. Record the Windows build, drivers, QAIRT version, preset, grid, pass count, Sync or Async, capture route and source rate. Report the number of rounds, median and p95, and whether the outputs matched. Separate model timing, headless replay and live game measurements.

For power claims, report the counter source and [energy per fresh correction](docs/NPU_DEADLINES.md#measuring-energy-in-a-game). Mark missing readings as unavailable. Share a short table of results and keep raw logs local.
