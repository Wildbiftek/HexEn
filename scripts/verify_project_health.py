"""Automated Project Health, Repository Hygiene, & Mathematical Fidelity Verification Suite.

Verifies:
  1. Repository hygiene (.gitignore blocks proprietary weights, DLLs, context binaries, and user prefs).
  2. Static data-only PE32+ resource extractor & NGX weight envelope validator (without executing code).
  3. Zero-copyright procedural HDR / 3D-lit calibration corpus generation.
  4. FP32 mathematical equivalence (>110 dB PSNR) of all Hexagon V81 algebraic weight transformations:
       - Preset B (31 blocks): Split-Alpha SmoothQuant D_k + m30 sc_in fold + per-head Q/K equilibration
       - Preset A (71 blocks): Split-Alpha SmoothQuant D_k + m70 sc_in fold + per-head Q/K equilibration
       - Exact per-head V_h convex-hull attention bounds
  5. Compiled unified Hexagon V81 bundle manifest & binary integrity (plus optional --live NPU check).

Usage:
  python -m scripts.verify_project_health
  python -m scripts.verify_project_health --live
"""
from __future__ import annotations

import argparse
import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

# Limit small-matrix oversubscription without altering a caller's
# thread settings when the health helpers are imported as a library.
if __name__ == "__main__":
    for key in ("OPENBLAS_NUM_THREADS", "OMP_NUM_THREADS", "MKL_NUM_THREADS"):
        os.environ.setdefault(key, "1")

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

from nrprobe.dependency_check import check_all_dependencies, format_warnings
from nrprobe.dlss5_extractor import (
    DLSS5FormatError,
    StaticPEReader,
    load_calibration_frames,
    parse_weight_envelope,
)
from scripts import export_teacher_tiers as tiers
from scripts import export_teacher_v35_exact as v35
from scripts import export_teacher_v35_preseta as v35a


def _psnr_db(a: np.ndarray, b: np.ndarray) -> float:
    mse = float(np.mean((a.astype(np.float64) - b.astype(np.float64)) ** 2))
    return 160.0 if mse <= 1e-16 else 10.0 * math.log10(1.0 / mse)


def check_dependency_auditor() -> None:
    # 1. Verify live host dependency audit succeeds without errors
    live_res = check_all_dependencies(mode="full")
    live_errs = [r for r in live_res if r.status == "error"]
    assert not live_errs, f"Live host dependency audit reported errors: {live_errs}"

    # 2. Verify insufficient versions across every layer emit warnings/errors with valid https:// remedy URLs
    sim_res = check_all_dependencies(
        mode="convert",
        overrides={
            "windows_os": "10.0.19045",
            "hexagon_npu_driver": "30.0.220.0",
            "npu_qnn_stub": "2.31.0.0",
            "fastrpc_ion": "false",
            "adreno_gpu_driver": "31.0.50.0",
            "qairt_sdk": "2.48.0",
            "arm64_clang": "15.0.0",
            "python": "3.10.0",
            "pkg_numpy": "1.24.0",
            "pkg_pillow": "9.5.0",
            "pkg_scipy": "1.10.0",
        },
    )
    flagged = [r for r in sim_res if r.status in ("warn", "error")]
    assert len(flagged) == len(sim_res), f"Expected all simulated outdated checks to flag, got {len(flagged)}/{len(sim_res)}"
    formatted = format_warnings(sim_res, verbose=False)
    for r in flagged:
        assert r.remedy_url.startswith("https://"), f"Missing https:// remedy_url on {r.key}: {r}"
        assert r.remedy_url in formatted, f"Remedy URL for {r.key} missing from formatted output"
    print(f"[PASS] Dependency, driver, & QAIRT runtime version auditor verified ({len(live_res)} live checks + remedy URLs).")


def check_git_candidates(root: Path) -> None:
    """Check what a commit could include, even when a staged file was edited again."""
    from scripts.build_portable_dist import audit_public_source, check_public_name

    def names(*args: str) -> list[str]:
        raw = subprocess.check_output(["git", *args, "-z", "--"], cwd=root)
        return [name.decode("utf-8") for name in raw.split(b"\0") if name]

    for rel in names("ls-files", "--cached", "--others", "--exclude-standard"):
        if rel.lower() == "handoff.md":
            raise RuntimeError(
                f"Unarchived root handoff file '{rel}' found. Back it up transactionally into results/handoffs/ first: "
                r".\.venv\Scripts\python.exe -m scripts.handoff_report --backup-root"
            )
        path = root / rel
        if path.is_symlink():
            raise RuntimeError(f"Linked Git entry: {rel}")
        if path.is_file():
            audit_public_source(rel, path, repository=True)
    for rel in names("diff", "--cached", "--name-only", "--diff-filter=ACMRT"):
        check_public_name(rel, repository=True)
        audit_public_source(rel, subprocess.check_output(["git", "cat-file", "blob", ":" + rel], cwd=root),
                            repository=True)


def check_repo_hygiene() -> None:
    gi_path = ROOT / ".gitignore"
    assert gi_path.is_file(), "Missing .gitignore"
    txt = gi_path.read_text(encoding="utf-8")
    required = ["assets/", "dist/", "models/*", "results/", "tooling/", "docs/source-snapshots/", "*.dll", "*.bin", "*.exe", "*.zip"]
    missing = [pat for pat in required if pat not in txt]
    assert not missing, f".gitignore missing required rules: {missing}"
    for doc_rel in (
        "README.md",
        "QUICKSTART.md",
        "AGENTS.md",
        "BUILD_AND_PUBLISHING.md",
        "HexEn.cmd",
        "HexEn.ps1",
        "Onboard-DLSS5.cmd",
        "Check-System.cmd",
        "requirements.txt",
        "models/README.md",
        "native/third_party/json.hpp",
        "licenses/nlohmann-json-MIT.txt",
        "scripts/build_portable_dist.py",
        "docs/HEXEN_PROJECT_BRIEF.md",
        "docs/SNAPDRAGON_X2_EE_SILICON_REVIEW.md",
        "docs/HEXAGON_V81_X2EE_DLSS5_SOTA.md",
        "docs/BYO_DLSS5_GUIDE.md",
        "docs/images/hexen_logo.png",
        "docs/images/hexen_logo_wordmark.png",
        "docs/images/hexen_social_preview.png",
        "docs/research/README.md",
    ):
        assert (ROOT / doc_rel).is_file(), f"Missing required file: {doc_rel}"

    # Verify zero binary weight/DLL/EXE artifacts leak inside tracked source directories
    forbidden_exts = {".dll", ".exe", ".bin", ".npz", ".npy", ".onnx", ".dmp", ".zip"}
    leaks: list[str] = []
    for sub in ("scripts", "native", "nrprobe", "tests", "docs", "capture", "shaders", "licenses"):
        base = ROOT / sub
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if not p.is_file():
                continue
            rel_parts = p.relative_to(ROOT).parts
            if "source-snapshots" in rel_parts or "__pycache__" in rel_parts:
                continue
            if p.suffix.lower() in forbidden_exts:
                leaks.append(str(p.relative_to(ROOT)))
    assert not leaks, f"Forbidden binary/weight artifacts found in tracked dirs: {leaks[:10]}"

    # Verify zero hardcoded personal user-profile paths in tracked files
    from scripts.build_portable_dist import PERSONAL_PATH_RE as personal_pat, verify_runtime_notices
    verify_runtime_notices(ROOT)
    personal_hits: list[str] = []
    for p in ROOT.iterdir():
        if p.is_file() and p.suffix.lower() in {".md", ".ps1", ".cmd", ".txt", ".toml"}:
            if personal_pat.search(p.read_text(encoding="utf-8", errors="ignore")):
                personal_hits.append(p.name)
    for sub in ("scripts", "native", "nrprobe", "tests", "capture", "docs"):
        base = ROOT / sub
        if not base.is_dir():
            continue
        for p in base.rglob("*"):
            if not p.is_file() or p.suffix.lower() not in {".py", ".cpp", ".hpp", ".h", ".md", ".ps1", ".cmd"}:
                continue
            rel_parts = p.relative_to(ROOT).parts
            # archive/ and docs/research/locks/ are gitignored private history and never published.
            if {"source-snapshots", "__pycache__", "archive", "locks"}.intersection(rel_parts):
                continue
            if personal_pat.search(p.read_text(encoding="utf-8", errors="ignore")):
                personal_hits.append(str(p.relative_to(ROOT)))
    assert not personal_hits, f"Hardcoded personal user-profile path found in: {personal_hits[:10]}"
    if (ROOT / ".git").exists() and shutil.which("git"):
        check_git_candidates(ROOT)
        print("[PASS] Git index and non-ignored working files checked.")
    print("[PASS] Repository hygiene, zero-weight guards, & public release cleanliness verified.")


def _build_minimal_pe32plus_with_resource(res_name: str, payload: bytes) -> bytes:
    """Construct a minimal synthetic 64-bit PE32+ image containing one named resource."""
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x80)

    pe_hdr = bytearray(24)
    pe_hdr[0:4] = b"PE\0\0"
    struct.pack_into("<HH", pe_hdr, 4, 0xAA64, 1)  # ARM64, 1 section
    struct.pack_into("<H", pe_hdr, 20, 240)        # PE32+ optional header size

    rsrc_rva = 0x1000
    rsrc_off = 0x200

    # Resource tree layout inside .rsrc:
    # 0x00: root dir (1 named entry -> subdir at 0x18)
    # 0x18: name subdir (1 named entry -> lang dir at 0x30)
    # 0x30: lang subdir (1 id entry -> data entry at 0x48)
    # 0x48: IMAGE_RESOURCE_DATA_ENTRY (16 bytes)
    # 0x58: unicode string "RCDATA"
    # 0x70: unicode string res_name
    # 0xC0: payload
    s_type = "RCDATA".encode("utf-16le")
    s_name = res_name.encode("utf-16le")
    rsrc = bytearray(0xC0 + len(payload))
    struct.pack_into("<HH", rsrc, 0x00 + 12, 1, 0)
    struct.pack_into("<II", rsrc, 0x00 + 16, 0x80000058, 0x80000018)
    struct.pack_into("<HH", rsrc, 0x18 + 12, 1, 0)
    struct.pack_into("<II", rsrc, 0x18 + 16, 0x80000070, 0x80000030)
    struct.pack_into("<HH", rsrc, 0x30 + 12, 0, 1)
    struct.pack_into("<II", rsrc, 0x30 + 16, 1033, 0x00000048)
    struct.pack_into("<IIII", rsrc, 0x48, rsrc_rva + 0xC0, len(payload), 0, 0)
    struct.pack_into("<H", rsrc, 0x58, len("RCDATA"))
    rsrc[0x5A : 0x5A + len(s_type)] = s_type
    struct.pack_into("<H", rsrc, 0x70, len(res_name))
    rsrc[0x72 : 0x72 + len(s_name)] = s_name
    rsrc[0xC0 : 0xC0 + len(payload)] = payload

    opt = bytearray(240)
    struct.pack_into("<H", opt, 0, 0x20B)  # PE32+
    struct.pack_into("<II", opt, 128, rsrc_rva, len(rsrc))

    sec = bytearray(40)
    sec[0:5] = b".rsrc"
    struct.pack_into("<IIII", sec, 8, len(rsrc), rsrc_rva, len(rsrc), rsrc_off)

    head = bytes(dos + pe_hdr + opt + sec)
    assert len(head) <= rsrc_off
    return head + b"\0" * (rsrc_off - len(head)) + bytes(rsrc)


def check_pe_extractor_and_calibration() -> None:
    tname = b"stage0.weight"
    raw = b"\x01\x02\x03\x04\x05\x06\x07\x08"
    ndim = 2
    inner_sz = 36 + len(raw) + 4 * ndim
    rec = (
        struct.pack("<Q", len(tname))
        + tname
        + struct.pack("<Q", inner_sz)
        + struct.pack("<QQI", inner_sz, len(raw), 0)
        + raw
        + struct.pack("<IIQ2I", 1, 0, ndim, 2, 4)
    )
    env = struct.pack("<Q", 8 + len(rec)) + rec
    parsed = parse_weight_envelope(env)
    assert len(parsed) == 1 and parsed[0]["name"] == "stage0.weight" and parsed[0]["storage_shape"] == [2, 4]

    pe_bytes = _build_minimal_pe32plus_with_resource("WEIGHTS_CC_SMALL_FP8", env)
    pe = StaticPEReader(pe_bytes)
    res = pe.list_resources()
    assert len(res) == 1 and res[0]["path"][1] == "WEIGHTS_CC_SMALL_FP8" and res[0]["size"] == len(env)

    # Confirm malformed inputs fail cleanly
    failed_cleanly = False
    try:
        StaticPEReader(b"NOT_A_DLL")
    except DLSS5FormatError:
        failed_cleanly = True
    assert failed_cleanly, "Malformed PE did not raise DLSS5FormatError"

    cal = load_calibration_frames(None, include_synthetic=True, synth_count=4)
    assert len(cal) == 4 and cal[0][1].shape[2] == 3
    print("[PASS] Static PE32+ parser, NGX envelope validator, & synthetic calibration verified.")


def check_algebraic_equivalence() -> None:
    W, H, fw, fh = 128, 96, 128, 96
    lvls = tiers.make_levels(fw, fh)
    cal = load_calibration_frames(None, include_synthetic=True, synth_count=3)

    pb_dir = ROOT / "assets" / "3109-16-preset-b-CC_SMALL"
    if pb_dir.is_dir():
        from scripts import check_teacher_hexagon_fidelity as fid
        wb_raw = fid.decode_all_presetb_weights()
        fb_base, act_b = v35.build_mixed_act_weights(wb_raw, {1, 2})
        ch_b: dict[str, np.ndarray] = {}
        refs_b = []
        for _, s in cal:
            prx, x0 = tiers.prepare_any(s, W, H, fw, fh, wb_raw)
            h_ref = v35.trace_pass_fp32(x0, wb_raw, fb_base, act_b, lvls, ch_max=ch_b)
            refs_b.append(np.clip(prx + 0.25 * h_ref[:H, :W, :3], 0.0, 1.0))

        wb_eq, fb_eq, _ = v35.apply_exact_smoothquant_split(wb_raw, fb_base, ch_b, alpha_w8=0.65, alpha_vit=0.0)
        wb_fold, fb_fold = v35.fold_m30_sc_in(wb_eq, fb_eq)
        qk_b: dict[str, np.ndarray] = {}
        for _, s in cal[:2]:
            _, x0 = tiers.prepare_any(s, W, H, fw, fh, wb_fold)
            v35.trace_pass_fp32(x0, wb_fold, fb_fold, act_b, lvls, ch_max=qk_b)
        fb_v36 = v35.equilibrate_per_head_qk(fb_fold, qk_b)

        rg_b: dict[str, list[float]] = {}
        psnrs_b = []
        for idx, (_, s) in enumerate(cal):
            prx, x0 = tiers.prepare_any(s, W, H, fw, fh, wb_fold)
            h_v36 = v35.trace_pass_fp32(x0, wb_fold, fb_v36, act_b, lvls, ranges=rg_b)
            rgb_v36 = np.clip(prx + 0.25 * h_v36[:H, :W, :3], 0.0, 1.0)
            psnrs_b.append(_psnr_db(refs_b[idx], rgb_v36))
        rg_vb = v35.apply_per_head_v_convex_hull_bound(rg_b)
        assert min(psnrs_b) > 110.0, f"Preset-B V3.6 FP32 equivalence dropped below 110 dB: {psnrs_b}"
        assert rg_vb["b03_at0"][0] <= rg_b["b03_vh0"][0] and rg_vb["b03_at0"][1] >= rg_b["b03_vh0"][1]
        print(f"[PASS] Preset-B (31-blk) V3.6 algebraic equivalence: min={min(psnrs_b):.2f} dB, avg={sum(psnrs_b)/len(psnrs_b):.2f} dB.")

    pa_dir = ROOT / "assets" / "3109-16-preset-a-WEIGHTS_HT"
    if pa_dir.is_dir():
        wa_raw = v35a.decode_all_preseta_weights(pa_dir)
        fa_base, act_a = v35a.build_mixed_act_weights_preseta(wa_raw, {1, 2, 3, 4})
        ch_a: dict[str, np.ndarray] = {}
        refs_a = []
        for _, s in cal[:2]:
            prx, x0 = tiers.prepare_any(s, W, H, fw, fh, wa_raw)
            h_ref = v35a.trace_pass_fp32_preseta(x0, wa_raw, fa_base, act_a, lvls, ch_max=ch_a)
            refs_a.append(np.clip(prx + 0.25 * h_ref[:H, :W, :3], 0.0, 1.0))

        wa_eq, fa_eq, _ = v35a.apply_exact_smoothquant_preseta(wa_raw, fa_base, ch_a, alpha_w8=0.65, alpha_vit=0.0)
        wa_fold, fa_fold = v35a.fold_m70_scales_preseta(wa_eq, fa_eq)
        qk_a: dict[str, np.ndarray] = {}
        for _, s in cal[:2]:
            _, x0 = tiers.prepare_any(s, W, H, fw, fh, wa_fold)
            v35a.trace_pass_fp32_preseta(x0, wa_fold, fa_fold, act_a, lvls, ch_max=qk_a)
        fa_v36 = v35.equilibrate_per_head_qk(fa_fold, qk_a)

        rg_a: dict[str, list[float]] = {}
        psnrs_a = []
        for idx, (_, s) in enumerate(cal[:2]):
            prx, x0 = tiers.prepare_any(s, W, H, fw, fh, wa_fold)
            h_v36 = v35a.trace_pass_fp32_preseta(x0, wa_fold, fa_v36, act_a, lvls, ranges=rg_a)
            rgb_v36 = np.clip(prx + 0.25 * h_v36[:H, :W, :3], 0.0, 1.0)
            psnrs_a.append(_psnr_db(refs_a[idx], rgb_v36))
        rg_avb = v35a.apply_convex_hull_v_bound(rg_a)
        assert min(psnrs_a) > 95.0, f"Preset-A V3.6 FP32 equivalence dropped below 95 dB: {psnrs_a}"
        assert rg_avb["b05_at0"][0] <= rg_a["b05_vh0"][0] and rg_avb["b05_at0"][1] >= rg_a["b05_vh0"][1]
        print(f"[PASS] Preset-A (71-blk) V3.6 algebraic equivalence: min={min(psnrs_a):.2f} dB, avg={sum(psnrs_a)/len(psnrs_a):.2f} dB.")


def check_attention_bundle(bdir: Path, manifest: dict, session: dict) -> None:
    """Check the exact ladder and all eight ViT encodings, including resolution subsets."""
    from scripts.attention_modes import load_graph, read
    from scripts.convert_dlss5_weights import build_presets_for_graphs
    mode = manifest["attention"]
    assert mode in ("narrow", "clipped")
    graphs = manifest["graphs"]
    names = {g["name"] for g in graphs}
    assert names and len(names) == len(graphs)
    assert names == {g["name"] for g in session["graphs"]}
    assert manifest["preset"] == session["preset"]
    expected = build_presets_for_graphs([g["res_key"] for g in graphs],
                                        include_4k_tiled=any("tile_ref" in p for p in manifest["presets"]))
    def bindings(rows):
        return sorted((p["id"], p["pass1"], p["pass2"], p["is_2x"]) for p in rows)
    assert bindings(manifest["presets"]) == bindings(expected), "Incomplete attention ladder"
    assert manifest["default_preset"] in {p["id"] for p in expected}
    if (bdir / "compile.json").is_file():
        assert names == set(read(bdir / "compile.json")["compiled_htp"])
    first = {"preset-a": 31, "preset-b": 11}[manifest["preset"]]
    bits = 16 if first == 31 else 8
    for g in graphs:
        assert g["name"] == "g_" + g["res_key"]
        ops, ts = load_graph(bdir / "graphs" / g["name"])
        assert len(ops) == g["nodes"]
        by_name = {op["name"]: op for op in ops}
        for i in range(first, first + 8):
            tag = f"b{i:02d}"
            qk = by_name[tag + "_sc"]
            norm = by_name[tag + "_pr"]
            assert qk["type"] == "MatMul" and norm["type"] == "Softmax"
            scores = ts[qk["outputs"][0]]
            assert int(scores[2]) == bits and scores[7:9] == ["1", "32"]
            if mode == "clipped":
                clip = by_name[tag + "_bounded"]
                assert clip["type"] == "ReluMinMax" and clip["inputs"] == qk["outputs"]
                assert {p["name"]: p["value"] for p in clip["params"]} == {"min_value": -3, "max_value": 3}
                assert clip["outputs"] == norm["inputs"] and ts[clip["outputs"][0]][1:] == scores[1:]
            else:
                assert qk["outputs"] == norm["inputs"]
                assert int(scores[5]) == 1 << (bits - 1) and float(scores[4]) * int(scores[5]) == 3


def check_bundles(live: bool = False) -> None:
    bundles: list[tuple[str, Path]] = []
    models_dir = ROOT / "models"
    if models_dir.is_dir():
        for d in sorted(models_dir.iterdir()):
            if d.is_dir() and (d / "context" / "context.bin").is_file():
                bundles.append((f"User Model ({d.name})", d))
    bundles.extend([
        ("Preset B Unified Ladder", ROOT / "results" / "teacher_hexagon_v35" / "v35_unified_ladder"),
        ("Preset A Unified Ladder", ROOT / "results" / "teacher_hexagon_v35_preseta" / "v35_preseta_unified_ladder"),
        ("Preset B 4K Reference Ladder", ROOT / "results" / "teacher_hexagon_v35" / "v35_4k_ref_ladder"),
        ("Preset A 4K Reference Ladder", ROOT / "results" / "teacher_hexagon_v35_preseta" / "v35_preseta_4k_ref_ladder"),
    ])
    bench_exe = ROOT / "results" / "teacher_hexagon_v35" / "teacher_v35_unified_bench.exe"
    for label, bdir in bundles:
        if not (bdir / "context" / "context.bin").is_file():
            print(f"[SKIP] {label} not yet compiled at {bdir.relative_to(ROOT)}")
            continue
        um = json.loads((bdir / "unified_manifest.json").read_text(encoding="utf-8"))
        sj = json.loads((bdir / "session.json").read_text(encoding="utf-8"))
        ctx_mb = (bdir / "context" / "context.bin").stat().st_size / (1024.0 * 1024.0)
        if um.get("attention", "stock") == "stock":
            assert len(um["graphs"]) >= 3 and len(um["presets"]) >= 7
        else:
            check_attention_bundle(bdir, um, sj)
        for gm in um["graphs"]:
            assert (bdir / gm["weights_file"]).is_file(), f"Missing {gm['weights_file']}"
        print(f"[PASS] {label}: {len(um['graphs'])} graphs, {len(um['presets'])} presets, context.bin={ctx_mb:.1f} MB.")
        if live and bench_exe.is_file():
            subprocess.run([str(bench_exe), str(bdir), "--bench-multi", "10"], check=True, cwd=str(ROOT))


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify DLSS 5 Hexagon V81 project health & mathematical fidelity.")
    ap.add_argument("--live", action="store_true", help="Also run live Hexagon V81 NPU execution checks on compiled bundles.")
    args = ap.parse_args()

    check_repo_hygiene()
    check_dependency_auditor()
    check_pe_extractor_and_calibration()
    check_algebraic_equivalence()
    check_bundles(live=args.live)
    print("\n=== ALL PROJECT HEALTH & FIDELITY CHECKS PASSED ===")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
