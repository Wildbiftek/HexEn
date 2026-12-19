# Reporting a security issue in HexEn

For a release report, include the release tag, Windows build and the
capture route. If a supposedly excluded overlay appears in a capture,
describe which window was selected and whether Hybrid was enabled.
Keep screenshots and full traces off public issue threads.

**Keep the details private.** On [HexEn's Security tab](https://github.com/Wildbiftek/HexEn/security), choose **Report a vulnerability** if available. This sends your report to the maintainers through GitHub.

If that button is missing, open a [contact request](https://github.com/Wildbiftek/HexEn/issues/new/choose) with only this question in the title and body.

> How can I privately contact the HexEn maintainer about a security issue?

Wait for a private channel before sharing details. Public issues, discussions and pull requests are visible to other readers. For an ordinary crash or display bug, use the [bug report form](https://github.com/Wildbiftek/HexEn/issues/new/choose).

## What to include privately

- The release tag or commit, Windows build, processor and relevant driver or QAIRT version. If a download looks wrong, include its filename and calculated SHA-256.
- The affected step, such as ZIP import, DLL parsing, model loading, capture or launcher setup. Describe what happened, who could be affected and what access was needed.
- Minimal steps using synthetic inputs where possible. Include only the relevant redacted error text. Mention any workaround you have verified.

Keep proprietary DLLs, archives containing them, extracted weights, compiled contexts, game captures, memory dumps and credentials out of the report. Remove account names, absolute paths, window titles and private URLs. A description of a file's structure is usually enough for the first report.

## Safe setup

Download the portable ZIP from [HexEn releases](https://github.com/Wildbiftek/HexEn/releases). Compare its SHA-256 with the release notes before extracting it. Stop if the values differ. The r4 and r5 executables are unsigned. A matching digest checks file contents against the published value. It does not prove publisher identity.

Use trusted SDKs, drivers and model sources. The importer parses the supplied NVIDIA DLL as data. The overlay loads native runtime libraries and consumes compiled models, so keep the installation folder and SDK search paths under your control.

Monitor capture can include other windows. Check the target before saving a snapshot. **Ctrl+Alt+P** saves raw, enhanced and split images under `results/snapshots/`. Inspect anything you intend to share, including diagnostic output.
