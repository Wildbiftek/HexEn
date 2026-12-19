# Later preset-B anatomy and student candidates

These smaller-model ideas are exploratory. The player uses locally imported Preset B weights. See [bundle requirements](BYO_DLSS5_GUIDE.md) before comparing model families.

NVIDIA announced the faster October DLSS 5 neural-rendering model on October 13, 2026. The later model inspected here is the 310.9.16.0 preset-B resource already used by the project. The pinned RDNA3 reconstruction and locally validated descriptor show 31 indexed components and 76 described layers. The older OpenDLSS-NR revision describes a 71-component design. The later model keeps the same architectural roles with fewer shifted-window stages. [NVIDIA announcement](https://www.nvidia.com/en-us/geforce/news/dlss-5-faster-ai-model-hogwarts-legacy-rtx-spark-laptops/) · [Pinned preset-B descriptor](https://github.com/mauri870/DLSSNR-RDNA3/blob/aa3922846437185fbc94eaf62243f2e00d323408/linux/package/model-tools/descriptor-small.json) · Preset-B extraction · [Older network](https://github.com/maanHimself/OpenDLSS-NR/blob/9d08f4184bbcb9d858e2fb7a7834ec0837a9d2f1/docs/network.md)

| Role | Later preset B | Student candidate |
| --- | --- | --- |
| Local encoder and decoder | Twenty-two indexed window components include the entry and exit blocks. The plan keeps shifted windows, nonlinear channel processing and cosine-normalized Q/K. | Add a small four-phase cosine-window residual at the 24×40 feature grid. Use nonwrapping boundaries, a fixed distance prior and an eight-channel value projection. Keep the existing fine spatial path and compare against a matched unshifted window. |
| Global context and skips | Global ViT components 11–18 retain FFNs and attention across bottleneck tokens. Component 19 is the upsample transition. Decoder stages reuse encoder skips. | Keep the current fine/coarse fusion and nonlinear decoder. A separate candidate replaces the 60-token dot scores with cosine scores while keeping the trunk, values, and output projection fixed. |
| History and output | The initial lift has reprojected previous-output color lanes. The final head adds a signed RGB residual and provides a sigmoid history fraction. Preset B uses a blend scale of 0.76708984375. Motion for the input can be selected using depth, and the output uses the current pixel's own motion. | Add a motion-aligned conditioning branch for the signed edit, then a separately learned per-pixel history blend. Both can be enabled independently around a single spatial evaluation. Require valid motion and reset the state across cuts or frame gaps. |
| Artistic conditioning | The recovered input path retains tone, style, structure, skin and mask features and seeded noise. | Keep the existing fixed-look and exact strength-zero path for the SDR comparison. Independent learned controls and noise require suitable varied targets before training candidates for them. |

The locations and operators above follow the recovered implementation. NVIDIA's public report independently describes color, motion and carried state as inputs at inference. [Later plan](https://github.com/mauri870/DLSSNR-RDNA3/blob/aa3922846437185fbc94eaf62243f2e00d323408/linux/src/core/nr_native_plan_data_small.hpp) · [History input](https://github.com/mauri870/DLSSNR-RDNA3/blob/aa3922846437185fbc94eaf62243f2e00d323408/linux/shaders/rdna3/include/image_input.glsl#L111) · [History output](https://github.com/mauri870/DLSSNR-RDNA3/blob/aa3922846437185fbc94eaf62243f2e00d323408/linux/shaders/rdna3/fswin_t.comp#L3618) · [NVIDIA research](https://research.nvidia.com/labs/adlr/DLSS5/)

## Recorded candidate results

The local trial fits only the 8×27 RGB readout using 76 existing training frames. Q/K/V are slices of the frozen student's global projections. The test checks cosine scale invariance, cross-window influence, zero-vector behavior and isolation across image borders. The global trial fits one positive temperature against centered scores on 28 original training frames. Its 88.4% relative score residual shows how much of the old score pattern remains outside the calibrated cosine approximation. Both trials score the same known held-out sleeve and backpack pairs against the selected two-reset-pass target. Neither changes the retained comparison weights.

| Known evaluation arm | Sleeve error | Backpack error | Worst scene increase |
| --- | ---: | ---: | ---: |
| Retained spatial baseline | 15.83 | 8.38 | 0 |
| Unshifted cosine windows | 16.61 | 8.59 | +0.267 |
| Four-phase shifted cosine windows | 18.29 | 7.51 | +0.500 |
| Calibrated global cosine | 17.39 | 9.67 | +0.175 |

Scores are RGB8 RMS. The shifted arm improves the backpack and worsens the sleeve and whole scene. The calibrated global swap worsens both materials. The global diagnostic recomposes the decoder from the frozen encoder cache, and its dot-product control closes bitwise before testing the swap. Keep the experiments as separate variants. A future cosine test should train Q/K under normalization and measure the signed response to distant context, since scale calibration alone leaves a large change in score geometry. Shifted-window results · Global-cosine results

The history adapter fits two active steps of the archived rendered fixture, with the first active step after a cut reserved for scoring. It reproduces both teacher training heads and their composed outputs exactly. The held diagnostic supplies the teacher reset image as the starting edit to isolate the temporal paths. On that step, whole-frame RMS to the carried teacher is **0.498** with reset only, **0.486** with blend only, **1.033** with input conditioning only, and **0.989** with both. The prototype's pre-blend conditioning runs in a small side branch around the frozen spatial student. A separate integration smoke test runs the actual one-pass student exactly once per frame and checks cut, gap, invalid history surfaces, offscreen history and exact zero-strength bypass. History decisions · Held fixture comparison

The blend path did better in that fixture. On 72 archived Returnal frames it changes accepted pixels by about 0.02 RGB8 RMS and falls short of the motion score gate in all three clips. A separate controlled replay verifies the supplied-motion path across cuts and newly revealed pixels, with a 0.40% score change. Sequential reference interventions show a larger input-side effect than final-blend effect in both held encounters. Two tested ways of reusing the student's existing inputs miss the held gates. Keep the existing one-pass spatial review as the user-facing comparison. Device export, trained quantized verification and complete latency remain open. Recorded history tests and synchronized input format

## Reproduce

```powershell
$env:OPENBLAS_NUM_THREADS='4'
$base='results/returnal_suit_lighting_capture'
./.venv/Scripts/python.exe -B -m scripts.fit_returnal_shifted_cosine --labels "$base/paired_suit_complete_assembled" --coverage "$base/two_pass_coverage_labels" --inverted "$base/inverted_cue_fit" --out "$base/shifted_cosine_reproduction"
./.venv/Scripts/python.exe -B -m scripts.test_returnal_global_cosine_candidate --labels "$base/paired_suit_complete_assembled" --inverted "$base/inverted_cue_fit" --out "$base/global_cosine_reproduction"
./.venv/Scripts/python.exe -B -m scripts.fit_returnal_history_candidate --labels "$base/paired_suit_complete_assembled" --inverted "$base/inverted_cue_fit" --out "$base/history_reproduction"
```
