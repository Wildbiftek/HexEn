# Sources inspected on 2026-10-24

This October notebook records early source and model-format research.
A later local check of build 310.9.16.0 found both preset resources.
Extraction used static data reads. For the current import procedure see
[the BYO guide](BYO_DLSS5_GUIDE.md). For the original measurements see
[the Preset B archive](research/PRESET_B_MEASUREMENTS.md).

## Pinned sources

* [SamG-Coder/OpenDLSS-NR-WebCuda at e0b1c7f](https://github.com/SamG-Coder/OpenDLSS-NR-WebCuda/tree/e0b1c7feab41dc9801ebdaa5aaf9a3018d8356bc): inspected `scripts/extract-model.mjs` and `src/dll-model.js`. The unchanged CLI extracted `WEIGHTS_HT` from the local newer DLL; its four static parser tests pass. No DLL execution occurs.
* [mauri870/DLSSNR-RDNA3 at aa39228](https://github.com/mauri870/DLSSNR-RDNA3/tree/aa3922846437185fbc94eaf62243f2e00d323408): inspected the static PE/weight inspector, old/small descriptors, native plan generation, matrix unpackers and published model hashes. `descriptor-small.json` names the exact local DLL hash. The 31-component preset-B topology shares the block families but has fewer window blocks. The 512-working-resolution shapes and the extra first-level alignment rule were checked against `nr_native_plan.cpp`.
* The same source supplies published image captures and sequence reports for both models. `results/public_reference_catalog.json` records paths and hashes. These are author-reported reference captures, not locally generated NVIDIA outputs or native block-boundary fixtures.

The new model resource contains 77 records and 113,887,490 packed payload bytes.
The old resource contains 153 records and 147,683,778 packed payload bytes.
Exact record validation includes the 16-byte C32 downsample tail, final-head tail,
and each ViT expansion tail. All stage coverage is contiguous and hash checked.
The decoded representatives additionally match 13 complete matrix reconstructions;
12 canonical outputs match the pinned newer source's published hashes.

Exact revisions and SHA256 hashes are in `../sources-lock.json`. The upstream
working trees are excluded from Git and recreated by `scripts/fetch_sources.ps1`.

* [Reconstruction README, pinned](https://github.com/frieddeli/opendlss-nr/blob/9d08f4184bbcb9d858e2fb7a7834ec0837a9d2f1/README.md): targets 310.8.0 and explicitly excludes NVIDIA weights and native output fixtures.
* [Network](https://github.com/frieddeli/opendlss-nr/blob/9d08f4184bbcb9d858e2fb7a7834ec0837a9d2f1/docs/network.md), [numerics](https://github.com/frieddeli/opendlss-nr/blob/9d08f4184bbcb9d858e2fb7a7834ec0837a9d2f1/docs/numerics.md), [execution](https://github.com/frieddeli/opendlss-nr/blob/9d08f4184bbcb9d858e2fb7a7834ec0837a9d2f1/docs/execution.md), and [weights](https://github.com/frieddeli/opendlss-nr/blob/9d08f4184bbcb9d858e2fb7a7834ec0837a9d2f1/docs/weights.md) were cross-checked against `nr_graph.cpp`, `reference.cpp`, `nr_model.cpp` and the attention shaders. These remain community reconstruction claims except where this prototype validates them.
* [ORT QNN EP documentation](https://onnxruntime.ai/docs/execution-providers/QNN-ExecutionProvider.html) describes strict CPU fallback control and QNN GPU floating-point use. Its older installation snippets do not fully describe the installed plugin architecture.
* [Current QNN plugin source](https://github.com/onnxruntime/onnxruntime-qnn/blob/f86f217657b7e2412bb2006e297306b89ace3441/docs/execution_providers/QNN-ExecutionProvider.md) describes plugin registration, device selection, graph dumps, profiling and HTP precision options. The source is pinned separately from the installed binary package.
* [QNN EP v2.7.0 release](https://github.com/onnxruntime/onnxruntime-qnn/releases/tag/v2.7.0) reports QAIRT 2.51.0 compatibility. The installed package's `build_and_package_info.py` independently reports `qnn_version = '2.51.0'`.
* [Qualcomm QAIRT overview](https://docs.qualcomm.com/nav/home/QNN_general_overview.html?product=924033590759186372), [HTP backend](https://docs.qualcomm.com/bundle/publicresource/topics/80-63442-10/htp_backend.html), [GPU backend](https://docs.qualcomm.com/bundle/publicresource/topics/80-63442-10/gpu_backend.html), and [Windows DSP loading/signatures](https://docs.qualcomm.com/bundle/publicresource/topics/80-63442-10/dsp_lib_loading.html?product=1601111740010412) were consulted for Windows libraries, supported floating-point paths and signing constraints. Qualcomm's direct HTML responses are identical JS shells for several URLs; saved shell hashes are retrieval evidence, not a claim that full SDK documentation was downloaded. Search-indexed primary-source text and actual installed runtime/source were used where full pages were unavailable.

## Details that changed implementation choices

There is no ordinary LayerNorm in these blocks: cosine Q/K normalization is the
relevant reduction. FFN runs before attention. The four origins are `(0,0)`,
`(-4,-4)`, `(-4,0)`, `(0,-4)`; a roll plus masking would implement a different
network. Both out-of-field zero keys and their priors remain in the denominator.
The native softmax reduction uses physical 4x4 key order. The global exponential
uses half-converted constants, unnormalized FP8 weights, a post-PV reciprocal and
a correction for padded keys. The SiLU's bounded value is used inside its
polynomial, but the final multiplication uses the **original** value.

The model is resolution preserving and produces an RGB residual plus a history
blend logit. Reprojection, history reset, conditioning and frame noise remain
external requirements. No independent image tiling assumption is used here.

Although indexed 0..70, component 39 is a decoder transition, leaving **70
attention/FFN blocks** in the source's actual dispatch topology. The arithmetic
inventory respects that distinction. The README's 71-block name is retained as
the model identity, not interpreted as 71 identical transformer bodies.

The literal source and numerical fixture, rather than prose shorthand, govern
rounding. Primitive checks pass; no missing native fixture is counted as a pass.
The FP16 deployment normalizer uses `6e-8`, the smallest nonzero half-scale
epsilon used here, while FP32 uses `1e-12`. Early exported ONNX metadata mentions
the FP32 value generically; this note corrects that description without changing
the measured artifacts or their recorded hashes.

Public weight searches found copies of the architecture documentation, proposed
training reports, and references to user-managed model directories; none
established an original downloadable 310.8.0 asset/fixture set. Trained substitutes
and newer models were not used.
