# AGENTS.md — AI Agent & Automation Runbook for **HexEn**

**r15 release map.** Output Auto and DX12 select [Overlap](docs/R15_PIPELINE.md#choose-a-rendering-path)
for eligible X2 HDR Hybrid windows. DX11 remains available. Compatible keeps the padded
CPU path. See the [profiles](docs/SNAPDRAGON_COMPATIBILITY.md) and
[manual](QUICKSTART.md#hybrid-gpu). Standalone native frame generation
runs without imported weights.
The separate `--scanout` executable is a source lab build.

> **HexEn** (*Hex*agon Neural Visual *En*hancer) is an independent overlay for Qualcomm Snapdragon X2 Elite and Elite Extreme on Windows 11 ARM64. It uses locally supplied DLSS 5 weights (**Preset B** `114.14M` and **Preset A** `145.76M`). See the [weight import terms](docs/BYO_DLSS5_GUIDE.md#before-you-import).

This guide gives AI coding agents (Antigravity, Claude Code, Codex, Cursor, Gemini CLI) and automation harnesses the exact architecture, non-negotiable safety/silicon invariants, non-interactive CLI commands, exit codes, and verification entrypoints for this workspace or portable distribution.

---

## 1. Architecture at a Glance

HexEn keeps neural inference off Adreno shaders. Windows capture and presentation still use graphics resources. Measure game frame times separately from NPU inference and CPU composition.

1. **Hexagon V81 NPU (`QAIRT 2.53.0.261127`, signed OS `QnnHtpV81StubDrv.dll 2.44+`; plus Snapdragon X1 `Hexagon V73` Community Preview auto-detection)**:
   - Executes all `31` blocks (Preset B, `114.14M`) or `71` blocks (Preset A, `145.76M`) in a single multi-graph `context.bin` (`0.0 ms` live switching across `1×` and chained `2×` presets), plus multi-stage zero-copy `QnnPartition` execution (`native/qnn_partition.hpp`, with consumer-lifetime ION reuse, stage-granular Async cut-abort `--partition-cut-abort`, default **8-stage** `All-O=3` ViT-split `A640_ALL_O3_CUTS` `A640` at `74.9–76.06 ms` unified / `7-stage O=3+O=2` fallback on 4K W8 & V73 at `76.44 ms` 4K with `0.00 MiB` spill, and default 5-stage `O=3+O=2` `B960` at `49.73 ms` `-45.6%`).
   - Connected via **zero-copy FastRPC cached `ION` shared memory** (`native/qnn_ion_shm.hpp`, `libcdsprpc.dll`, `rpcmem` heap `25`, `QNN_MEM_TYPE_ION`).
   - Default energy/latency policy: `BURST` `DCVS_V3` during active frames, `1000 µs` fixed FastRPC polling + `THREAD_PRIORITY_HIGHEST` wakeup QoS (`--rpc-polling-us 1000`), `HMX_TIMEOUT_INTERVAL_US = 30000`, `sleepLatency = 10`, automatic idle `DCVS_V3` relaxation after `>= 500 ms` of Bypass/quiescence, and `ThermalPacingGovernor` (`--thermal-guard`, `DUTY_CYCLE_MODE` above `38 W`).
2. **Oryon 18-Core ARM64 FP16 `NEON` (`4–8` `BELOW_NORMAL` threads, `<2–4%` total CPU)**:
   - Register-direct `16→32` feature lift (`0.20–0.26 ms`), `vld4q_u16` minimax-polynomial sigmoid temporal decode (`0.16 ms`), `2880×1800` (`5.18 MP`) Surface-Match / 4-tap RGB-JBU composition (`0.93–1.82 ms`), single-pass sub-cell pan alignment, deadzoned NEON `Surface Lock`, `LocalMotion` consensus (`native/local_motion.hpp`), `White Point` conditioning, automatic `IsWow64Process2` PRISM `x64`/`x86` `Share CPU`, plus L1-hot HUD Guard, Neural X-Ray, and Cursor/Loupe overlays (`native/universal_teacher_engine.hpp`, `native/overlay_post_view.hpp`).
   - **Do NOT replace NEON pixel composition with SVE2 or SME**: On X2 EE, non-streaming SVE2 is `128-bit` (`2.4–2.9×` slower gather/scatter) and 18 cores share `2` physical SME units (`2.00×` scaling cap; `6.7–6.9×` slower on 8-thread streaming pixels).
3. **Click-Through DirectComposition Overlay (`native/universal_hexagon_overlay.cpp`, `native/unified_overlay_panel.hpp`, `native/overlay_extras.hpp`, `native/hdr_pipeline.hpp`)**:
   - Foreground launches start **ON** in Async Quality (B on X2 `2x_320_384` at `1.35×` Boost, B on X Preview `1x_384` at `1.75×`, `LocalMotion` + `TemporalReprojection` + `Surface Lock: Balanced` ON by default); `--tray` starts paused.
   - **True 16-bit scRGB HDR (`--hdr auto|on|off`, `--hdr-white-nits <80..480>`, `Ctrl+Alt+R`, `Insert → Image → HDR`)**: Default `Auto` tracks Windows 11 "Use HDR" (`Win+Alt+B`) and "SDR content brightness" (`SDRWhiteLevel`) live per-monitor via `DisplayConfigGetDeviceInfo` (`type=15` distinguishing ACM WCG vs HDR, `type=11` `SDRWhiteLevel`) + fresh `IDXGIOutput6::GetDesc1()`. Runs end-to-end `DXGI_FORMAT_R16G16B16A16_FLOAT` (`DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`) across WGC (`DirectXPixelFormat_R16G16B16A16Float`), DXGI DesktopDup (`DuplicateOutput1` with `R16G16B16A16_FLOAT` + `R10G10B10A2_UNORM` ST.2084 PQ LUT), Oryon ARM64 FP16 NEON soft-knee perceptual proxy + 0-ULP-identity WCG/highlight-safe linear relighting, and `w × (h + 2)` DirectComposition swapchain.
   - 3-tier self-healing capture (`Window WGC → Monitor WGC → DXGI Desktop Duplication`), `WDA_EXCLUDEFROMCAPTURE` feedback immunity, driver-fenced full-subresource `UpdateSubresource` (never `D3D11_USAGE_DYNAMIC` + `MAP_WRITE_DISCARD` on Adreno WDDM), and **`w × (h + 2)`** MPO-disqualified swapchains with `Present1(1, 0)`.

---

## 2. Hard Safety, Licensing, & Silicon Invariants (DO NOT VIOLATE)

### A. Zero-Proprietary-Weights & Repository Hygiene
- **NEVER** commit, archive, or attach `nvngx_dlssnr.dll`, `context.bin`, `weights_*.bin`, `cpu_front_back_weights.bin`, `*.npz`, `*.npy`, `*.onnx`, or copyrighted game captures.
- **NEVER** `LoadLibrary` or execute `nvngx_dlssnr.dll`. Always extract weights statically via `nrprobe/dlss5_extractor.py` (`StaticPEReader` data-only PE32+ resource parser).
- **NEVER** hardcode personal user-profile paths (`C:\Users\<username>\...`) in any tracked source, script, doc, or `BUILD_INFO.json`.
- **Keep public images in `docs/images/`** — `.gitignore` ignores any directory named `assets/` at any depth.

### B. Verified Hexagon V81 / QNN HTP Invariants (See `docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md`)
- **Batch-1 Swin Rule**: Always keep `batch = 1` per head (`[1, n_win, 64, head_dim]`) in Swin attention; `batch > 1` reshapes trigger QNN HTP `optim_extfunc.cc` `bad concat`.
- **`U8 Gelu` vs. `U16 Sigmoid+Mul`**: Use single-op `Gelu(0.61400·x)·2.91784` on `U8` FFN blocks (`+4.05 dB` closer to `cubic_silu`), and **NEVER** use QNN HTP's `U16 Gelu` kernel (loses `-1.7 to -4.1 dB` with `0%` speedup — always keep 2-op `Sigmoid+Mul` on all `U16` FFN blocks).
- **Depth vs. Activation Bitwidth Law**: 31-block Preset B uses mixed `U8` (`b03..b30` + `b00` FFN/Attn; `b01..b02` + `b00` skip in `U16`). 71-block Preset A **must** use **`ALL-71 U16`** (`W8A16` + `W4A16-MSE` ViT, `10%` range margin, per-head `V_h` convex-hull bounds) to avoid 71-block `U8` quantization-staircase flicker.
- **Node Count, VTCM Cliff, & Heterogeneous `O=3+O=2` Partition Law**: Keep QNN HTP `O=3` graphs under `~8,000` nodes (`M4_bprep_win1` on `C>=256` keeps Preset A at `6,332–7,248` nodes) and lint exported graphs before compilation via `python -m scripts.dragonfly_v81 --lint` (and audit multi-stage ION reuse via `--audit-partition`). Enable per-graph `ENABLE_DLBC` on V81 spill-bearing grids (`384..960`; automatically disabled on `288`/`320` and on Hexagon `V73`). Use `opt_level = 3` on standard real-time graphs (`320..640` Preset B, `320..512` Preset A); for `Preset A 640×360`, standard V81 unified W4 now defaults to the **8-stage** `All-O=3` ViT-split `A640_ALL_O3_CUTS` `QnnPartition` (`--partition-a640`, **`74.9–76.06 ms`** unified vs `80.0 ms` 7-stage `O=2` core, **`0.00 MiB` spill**, bit-exact; while 4K W8, V73, and `--legacy-a640` use the 7-stage `O=3+O=2` fallback at **`76.44 ms`** 4K); for `Preset B 960×540` (`--profile ref4k`), use the default 5-stage `O=3` boundary + `O=2` interior `QnnPartition` (`--partition-b960`, **`49.73 ms`** vs `91.42 ms` monolithic `O=2`, **`-45.6%` / `1.84×`**, **`3.88 MiB` spill**, bit-exact).
- **Forbidden QAIRT Flags**: Never enable `ADAPTIVE_POLLING_TIME` (`+10.2 ms` / `2.23×` regression on `>=14 ms` graphs) or `ENABLE_DLBC_WEIGHTS` (rejected by driver).
- **Zero-Regression & Algebraic Parity**: Any weight/graph transform in `scripts/export_teacher_v35_exact.py` or `scripts/export_teacher_v35_preseta.py` must maintain `>140 dB` FP32 mathematical equivalence (audited by `scripts.verify_project_health`).

---

## 3. Non-Interactive CLI Playbook for Agents

Always run commands from the repository or portable root directory using `.\.venv\Scripts\python.exe` (or `python` if packages are installed globally).

### 3.1 Environment & Driver Audit (Machine-Readable JSON)
```powershell
.\.venv\Scripts\python.exe -m scripts.check_dependencies --json
# Or check a specific mode ("full" | "convert" | "overlay"), emit JSON, or print a succinct GitHub/forum card:
.\.venv\Scripts\python.exe -m scripts.check_dependencies --mode convert --json
.\.venv\Scripts\python.exe -m scripts.check_dependencies --community-report
.\.venv\Scripts\python.exe -m scripts.check_dependencies --forum --copy
# Standalone native diagnostic card (zero Python required):
.\bin\universal_hexagon_overlay.exe --diag-report results\diagnostics\hexen_community_report.md
```
- **Exit codes & JSON schema**: `0` = all required checks OK/warn, `1` = one or more `[ERROR]` items (`2` with `--strict` on warnings). `--json` emits `{"all_ok": bool, "has_errors": bool, "has_warnings": bool, "checks": [{"key", "status", "detected", "minimum", "recommended", "detail", "remedy", "remedy_url"}, ...]}`.
- **Prebuilt binaries**: If `bin\universal_hexagon_overlay.exe` and `bin\teacher_v35_unified_bench.exe` are present (portable layout), `llvm-mingw` `clang++` and Windows SDK WGC headers are **not** required unless rebuilding `native/*.cpp`.
- **QAIRT SDK lookup order**: `--qnn-sdk` → `QAIRT_SDK_ROOT` / `QNN_SDK_ROOT` → `<root>\qairt\<ver>` → `<root>\tooling\sdk\qairt\<ver>` → `C:\Qualcomm\AIStack\QAIRT\<ver>` → `C:\Program Files\Qualcomm\AIStack\QAIRT\<ver>`.

### 3.2 Headless BYO DLSS 5 Weight Onboarding (Zero GUI Prompts)
```powershell
# Convert BOTH Preset B (31-blk) and Preset A (71-blk, full 5-res 12-preset parity) into models\:
.\.venv\Scripts\python.exe -m scripts.onboard_dlss5 `
  --weights "<path\to\nvngx_dlssnr.dll>" `
  --preset both --no-dialog --no-launch

# Build Studio 4K (3840x2160) Still-Image Reference bundles (Preset B 4K W8-HQ + Preset A 4K ALL-71 U16 W8A16):
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights `
  --weights "<path\to\nvngx_dlssnr.dll>" `
  --preset both --profile ref4k

# Faster turnaround (3-res ladder, skip post-compile benchmark):
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights `
  --weights "<path\to\nvngx_dlssnr.dll>" `
  --preset preset-b --profile fast --skip-bench --output models\dlss5_presetb_unified

# Export graphs/manifests only (no NPU compilation — useful for dry-run / CI validation):
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights `
  --weights "<path\to\nvngx_dlssnr.dll>" `
  --preset preset-b --resolutions 320,384 --export-only --output models\dryrun_b

# Offline cross-compile a Snapdragon X (1st-Gen Hexagon V73) Community Preview bundle on an X2 host:
.\.venv\Scripts\python.exe -m scripts.convert_dlss5_weights `
  --weights "<path\to\nvngx_dlssnr.dll>" `
  --preset preset-b --profile fast --htp-arch v73 --output models\dlss5_presetb_fast_v73
```
- **Exit codes**: `0` = success, `1` = missing/outdated dependency or compile error, `2` = invalid/missing weights file or requested preset absent.

### 3.3 Compiled Bundle Layout (`models\<bundle>\`)
Every compiled bundle is self-contained and relocatable:
- `unified_manifest.json` — `format` (`"dlss5_hexagon_unified_v1"`), `preset` (`"preset-b"` | `"preset-a"`), `profile` (`"unified"` | `"fast"` | `"hq"` | `"ref4k"`), `default_preset`, `graphs[]` (`name`, `res_key`, `valid`, `field`, `in_scale`/`zp`, `out_scale`/`zp`, `weights_file`, `nodes`, `params_m`, `gop`), `presets[]` (`id`, `label`, `short`, `is_2x`, `pass1`, `pass2`, optional `"tile_ref": {"target_w", "target_h", "global_graph", "tile_graph", "overlap", "hf_radius"}` for `1x_4k_ref`/`2x_4k_ref`).
- `session.json` — QNN HTP graph/context options (`vtcm_mb=8`, default `opt_level=3` with per-graph `opt_level=2` on ultra-high-res `PB > 640` / `PA >= 640`, `hmx_timeout_us=30000`, `sleep_latency_us=10`, `zero_copy_ion=true`, per-graph `dlbc`), relative `graphs/g_*` paths.
- `context/context.bin` — Compiled Hexagon V81 multi-graph binary (loaded directly onto Hexagon V81).
- `weights_g_<res>.bin` — Per-resolution `W_lift` / `head` CPU front/back weights (`NRHYB002` format).

### 3.4 Automated Verification & Live Silicon Diagnostics
```powershell
# 1. Unit tests (passes on clean zero-weight clones & portable folders if tests/ is present):
.\.venv\Scripts\python.exe -m unittest discover -s tests -v

# 2. Repo hygiene, zero-weight/personal-path checks, PE32+ parser, >143 dB FP32 parity, & bundle integrity:
.\.venv\Scripts\python.exe -m scripts.verify_project_health

# 3. Live Hexagon V81 + WGC + DirectComposition end-to-end self-test (writes JSON report; supports --hdr auto|on|off):
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --sync --threads 8 --hdr auto --self-test results\selftest.json

# 4. Headless verification of all 9 overlay features (PNG WIC trio, HUD Guard, X-Ray, Loupe, PDH Watt rails, [✓] Sync checkbox & 4K tile_ref):
& "bin\universal_hexagon_overlay.exe" `
  --config "models\dlss5_presetb_unified" `
  --test-overlay-features "results\overlay_features_report.json"

# 5. Build / refresh the zero-installer copy-and-run portable distribution (dist\HexEn-Portable + .zip):
.\.venv\Scripts\python.exe -m scripts.build_portable_dist --zip
```

### 3.5 Launching the Overlay Programmatically
```powershell
# X2 default whole-screen Monitor 0 (Async 2x_320_384, 1.35x Boost, Surface Lock Balanced, auto PRISM Share CPU & Thermal Guard):
.\HexEn.ps1

# Explicit 0-lag Sync lockstep on Monitor 0:
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay --sync --threads 8

# Target a Borderless Windowed game by title substring with explicit preset, boost, Surface Lock & White Point:
.\.venv\Scripts\python.exe -m scripts.run_universal_overlay `
  --title "Returnal" --preset 2x_320_384 --boost 1.75 --surface-lock balanced --white-point auto --hud-guard --mini-panel --async --threads 8
```
- **Exit codes**: `0` = clean exit, `1` = runtime/build failure, `2` = missing bundle (`models\*`) or target PID not found.

---

## 4. Key File & Directory Map

| Path | Role |
| :--- | :--- |
| `HexEn.cmd` / `HexEn.ps1` | Primary launcher + automatic first-run `.venv` bootstrapper + auto-onboarding trigger |
| `Onboard-DLSS5.cmd` / `Check-System.cmd` | 1-click Windows launchers for BYO weight onboarding and system/driver readiness |
| `QUICKSTART.md` | Player manual covering setup, onboarding, [Foveated NR](QUICKSTART.md#foveated-nr-experimental), hotkeys and troubleshooting |
| `HexEn.exe` & `bin/` *(in portable dist)* | Prebuilt `-static` MIT native ARM64 executables (root windowed `HexEn.exe`, `bin/universal_hexagon_overlay.exe`, `bin/teacher_v35_unified_bench.exe`) + `bin/BUILD_INFO.json` |
| `models/` | User-onboarded Hexagon V81 bundles (`dlss5_presetb_unified/`, `dlss5_preseta_unified/`, etc.; gitignored) |
| `scripts/build_portable_dist.py` | Builds, audits (zero weights / zero personal paths), and smoke-tests `dist/HexEn-Portable` (+ `.zip`) |
| `scripts/onboard_dlss5.py` | Interactive Win32 file-picker & headless CLI BYO weight onboarding wizard |
| `scripts/convert_dlss5_weights.py` | End-to-end V3.6 algebraic shaper, synthetic calibrator, and multi-graph QNN HTP V81/V73 compiler (`--partition-a640`, `--partition-b960`, `--htp-arch`, `--vtcm-mb`, `--finalize-order`) |
| `scripts/dragonfly_v81.py` & `scripts/v81_trace.py` | Analytical Hexagon V81/V73 Crouton/HMX/VTCM graph linter (`--lint`), partition ION footprint auditor (`--audit-partition`), partition recommender, & signed QHAS Optrace analyzer |
| `scripts/handoff_report.py` | Zero-personal-path diagnostic & transactional versioned multi-agent handoff archiver (`results/handoffs/`) |
| `scripts/run_universal_overlay.py` | Overlay CLI launcher, window enumerator, and auto-builder (prefers prebuilt `bin/` if fresh) |
| `scripts/check_dependencies.py` & `nrprobe/dependency_check.py` | Driver, OS, FastRPC ION, QAIRT, toolchain, & Python auditor (`--json` supported) |
| `scripts/verify_project_health.py` | Hygiene, zero-weight, zero-personal-path, PE32+, and `>143 dB` FP32 equivalence verifier |
| `nrprobe/dlss5_extractor.py` | Data-only PE32+ resource reader (`WEIGHTS_CC_SMALL_FP8`, `WEIGHTS_HT`) & synthetic HDR calibrator |
| `native/universal_hexagon_overlay.cpp` | WGC/DXGI capture, `w × (h + 2)` DirectComposition presenter, worker loop, PRISM/thermal governors, & live self-tests |
| `native/qnn_partition.hpp` & `native/local_motion.hpp` | Zero-copy ION multi-stage `QnnPartition` executor (`O=3+O=2` `A640`) & Async block-motion/consensus warp |
| `native/universal_teacher_engine.hpp` | Oryon ARM64 FP16 NEON `W_lift`, `vld4q_u16` temporal decode, sub-cell Surface Lock, Surface-Match & 4-Tap RGB-JBU |
| `native/overlay_post_view.hpp` & `native/overlay_extras.hpp` | L1-hot HUD Guard, Neural X-Ray, Cursor/Loupe, WIC PNG trio, App Profiles, & PDH `NPU`/`SOC` Watt meter |
| `native/unified_overlay_panel.hpp` | Focus-safe floating `Insert` HUD & `244×28` Corner Mini-Pill |
| `native/foveated_nr.hpp` | Optional Sync 1× grid selection, center bounds and coordinate maps. See the [self-test checks](BUILD_AND_PUBLISHING.md#check-the-fovea-tab). |
| `native/qnn_ion_shm.hpp` & `native/qnn_dep_check.hpp` | Zero-copy FastRPC cached `ION` allocator (`rpcmem` heap `25`) & native Win32 QAIRT/driver resolver |
| `docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md` | Authoritative living ledger of every silicon-verified Hexagon V81 & X2 EE optimization |
| `docs/DRAGONFLY_V81_STUDY.md`, `docs/GAME_PACING.md`, & `docs/VISUAL_QUALITY_AND_ASYNC_STABILITY.md` | Signed QHAS Optrace V81 study, PRISM/thermal game pacing, & Async anti-detachment/White Point benchmarks |
| `docs/SNAPDRAGON_X2_EE_SILICON_REVIEW.md` | Full Antigravity & NEON Snapdragon X2 EE hardware review, scorecard, X3 wish list, & Mojo/MLIR analysis |
| `docs/BYO_DLSS5_GUIDE.md` & `BUILD_AND_PUBLISHING.md` | Detailed BYO conversion flags, clean-clone build steps, and public release audit runbook |

---

## 5. Multi-Agent Handoff & Transactional Archival Protocol (`results/handoffs/`)

To prevent concurrent or sequential AI/implementer sessions (Antigravity, Codex, Claude, Cursor) from overwriting each other's handoff notes or leaving stray `handoff.md` files in the public repo root:

- **Canonical Storage Location**: **`results/handoffs/`** (inside gitignored `results/`, so local machine paths, dirty working-tree snapshots, and private bundle timings stay permanently archived across sessions without ever leaking into Git commits or portable ZIPs).
- **Archive Structure**:
  - `results/handoffs/index.json` — transactional append-only ledger with monotonic versions (`v0001`, `v0002`, ...), UTC timestamps, Git short SHA, agent label, note, and SHA-256 digests.
  - `results/handoffs/handoff_vNNNN_<UTC>_<sha>.md` (+ `.json` or `.meta.json` sidecar) — immutable versioned snapshots (never overwritten).
  - `results/handoffs/LATEST.md` (and `LATEST.json`) — atomically updated pointer to the newest handoff for single-path onboarding.
- **Mandatory Backup Rule (Before Editing/Overwriting a Root `handoff.md`)**:
  ```powershell
  # Transactionally archive and cleanly remove any stray root handoff.md (SHA-256 verified before removal):
  .\.venv\Scripts\python.exe -m scripts.handoff_report --backup-root --agent external
  ```
- **End-of-Session Archival & Integrity Commands**:
  ```powershell
  # Auto-backs up any stray root handoff.md first, then generates & archives the next versioned snapshot:
  .\.venv\Scripts\python.exe -m scripts.handoff_report --archive --agent <your-agent> --note "Concise session summary"

  # Ingest an existing markdown handoff file without deleting it (add --remove-source to move):
  .\.venv\Scripts\python.exe -m scripts.handoff_report --ingest <path-to-handoff.md> --agent <author>

  # Inspect archive history and cryptographically verify every SHA-256 on disk:
  .\.venv\Scripts\python.exe -m scripts.handoff_report --list
  .\.venv\Scripts\python.exe -m scripts.handoff_report --verify-archive
  ```

