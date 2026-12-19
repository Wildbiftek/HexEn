# Standalone preset-B output capture

This standalone investigation is separate from the Windows Graphics
Capture path in the [r13 player](../QUICKSTART.md#hybrid-gpu). The
portable release does not require a capture plug-in. Keep all extracted
data and captures local.

Status: implemented and compiled for Windows x64; locally tested on Windows ARM64
under x64 emulation with Adreno D3D12. **NVIDIA creation/evaluation has not run.**
Transport testing does not establish that either RTX30 machine supports the
original FP8 model. No remote access is configured or assumed.

Extract `nr-capture-x64.zip` to a separate folder such as
`C:\Users\<your-user>\Documents\NR-Capture`. Keep executable, working directory and
capture outputs outside game installation folders. No game launch, injection,
hooks, registry changes or runtime patching are involved. Runtime DLLs are not
included. Supply authorized x64 core and `nvngx_dlssnr.dll` paths explicitly.
The original model must be version310.9.16.0, SHA256
`2bc19bc09a7b89dd44f73e2ac0108fcc586e2154bdd0830f242f4f040e28789f`.
Its earlier local installation path is now absent; retained weights remain
authenticated. The capture package does not search for or install another model.

From the extracted folder, inspect adapter numbers:

```powershell
.\capture_nr.exe --list-adapters
```

Then run (replace paths, adapter and application ID):

```powershell
.\capture_nr.exe --adapter 0 --app-id 0 --core 'C:\NR-runtime\_nvngx.dll' --model 'C:\NR-runtime\nvngx_dlssnr.dll' --category unmodified-nvidia-interface --request '.\requests\camera\request.json' --out '.\camera-run1' --repeats 3 --fresh-features 2
```

Application ID is explicit. The official SDK documents an NVIDIA-issued ID;
zero above is a diagnostic attempt, **not** a known accepted/registered identity.
Use your authorized ID when available. If initialization rejects it, retain the
failure; the host does not guess a ProjectID ABI or borrow a game's identity.
An unsupported GPU, format, size, model or runtime must similarly remain a failed
fixture. The original FP8 model may reject RTX30. Run Chelsea separately with
the request path to `requests\chelsea\request.json` and choose a new output folder.
`Run-Capture.ps1` provides the same arguments as a convenience wrapper when local
PowerShell script policy permits it. Always choose new output folders.

Each capture attempts two freshly created features, each with three Reset1
evaluations. The GPU fence limit is30s; the isolated worker's whole-job limit is
300s, including load/init/create/cleanup. Logs mark each phase. A process timeout
does not imply an execution timeout or unsupported arithmetic. The supervisor
terminates only its own job. Normal completion releases features/parameters,
shuts down NGX and releases resources. On a fence timeout the isolated worker
exits without destroying potentially in-flight resources; the OS cleans up.

Input bytes/hash, dimensions, RGBA format, padded upload/readback row pitch,
full-image subrects, resource states, typed controls, return codes, adapter LUID,
driver version, runtime versions/signatures/hashes, loaded modules, Windows build,
output hashes and repetition indices are retained. The readback `.bin` files are
unaltered tightly packed top-down little-endian RGBA floats. The default is
RGBA32F input and output; there is no automatic half-format or dimension fallback.
Only null history/depth/motion reset requests are supported. Output is initially
zeroed once, then reused as the output resource for the recorded repetitions.

Keep the **entire output folder**, including manifest, events and worker/NGX logs.
Effective noise and internal feature matching remain unresolved. Repeatable output
and stored controls are not proof of matched internal inputs or consumed controls.

Three categories remain separate:

1. `unmodified-nvidia-interface`: exact requested model, NVIDIA Authenticode core
   and model, NVIDIA hardware, raw composed output. Supports interface comparison.
2. `matched-internal-input`: requires externally supplied native prepared-feature
   capture with matching file hash; this host does not produce this category.
3. `compatibility-runtime`: separate command with `--category compatibility-runtime
   --compat-note 'describe exact runtime and arithmetic limitations'`. Still requires
   NVIDIA hardware and the same verified NGX-facing exports. Direct patched model
   entry points are not implemented. Never relabel this as original DLL execution.

For category3 invoke the executable directly with the same explicit arguments
used by Run-Capture.ps1, replacing the category and adding the note. Keep all
runtime/model hashes even if patched; do not reuse an original category fixture.

## Local checks and building

`--validate --request requests/camera/request.json --out validate-new` verifies
request identity, controls and exact upload bytes without loading NGX or a GPU.
`--self-test --adapter N --request ... --out transport-new` explicitly tests only
GPU upload/copy/readback and allows local non-NVIDIA hardware. It never loads NGX.
`--test-hang --job-timeout-ms 1000 --out timeout-new` tests worker termination.

Within the project, fetch pinned build headers using
`python scripts/fetch_capture_headers.py`, then run
`powershell -File scripts/build_capture.ps1`. The tested toolchain is
llvm-mingw20261020, host ARM64, target x86_64-w64-mingw32, C++17, static runtime.
MSVC x64 Native Tools builds can use `scripts/build_capture.ps1 -MSVC`; that branch
is supplied but untested because this machine has no installed MSVC C++ toolset.
No NGX import library is linked. ABI source references are in ABI_PROVENANCE.md.
Compiler executables are not included in the portable package.

## Comparing returned output

On the analysis machine:

```powershell
.venv\Scripts\python.exe scripts\compare_native_capture.py results\capture_reference\comparison_references\camera\deploy\reference.json C:\returned\camera-run1\manifest.json --out results\capture_reference\camera-native-comparison.json
```

The comparator authenticates tensor files and submitted inputs/controls, preserves
the evidence category and measures repetition variability. Native composed output
can be compared only with a composed RGB reference in the same dimensions/color
domain. Head tensors and unclipped raw RGB are refused. Native clipping/publication
is unresolved, so even accepted comparisons explicitly do not claim numerical
parity. RGB errors exclude alpha deliberately; alpha ranges are reported separately.
The new references use recovered arithmetic only in global blocks11–18, with the
frozen approximate encoder/decoder. Retain the supplied reference metadata.
