"""Step 1 offline realignment gate using real Hexagon V81 edits and offscreen D3D11/HLSL replay.

Evaluates shipping (`+-4` refineMotion), `wide8` (`+-8`), `wide12` (`+-12`), `none`,
`fresh`, and `full_D_hold` across 22 / 60 / 120 FPS, edit ages 1..3, steady pans
(250/1000/2000 px/s with 1.15x pillar parallax + independent orb), stops, reversals,
hard scene cuts, modal menu pop-ups, HUD halos, <16 px features, and corrected
frame-to-frame flicker `Delta(output - fresh)`.
"""
from __future__ import annotations

import argparse
import gc
import json
from pathlib import Path
import subprocess
import tempfile
import time
from typing import Any, Callable

import numpy as np

from scripts import correction_plane_study as cps
from scripts.proxy_area_study import downsample_proxy_area_hdr
from scripts.run_universal_overlay import COMPILER, ROOT

NATIVE_DIR = ROOT / "native"
HOME = ROOT / "results" / "realignment"
EXE_PATH = HOME / "realign_replay.exe"
SRC_PATH = ROOT / "tests" / "realign_replay.cpp"

FPS_LIST = (22, 60, 120)
AGES = (1, 2, 3)


def ensure_realign_exe() -> Path:
    """Compile tests/realign_replay.cpp -> results/realignment/realign_replay.exe if stale."""
    HOME.mkdir(parents=True, exist_ok=True)
    deps = [SRC_PATH, *NATIVE_DIR.glob("*.hpp"), Path(__file__)]
    if not EXE_PATH.exists() or any(p.stat().st_mtime_ns > EXE_PATH.stat().st_mtime_ns for p in deps):
        cmd = [
            str(COMPILER),
            "-std=c++17",
            "-O3",
            "-ffp-contract=off",
            "-ffile-prefix-map=" + str(ROOT) + "=.",
            "-static",
            "-Wl,--stack,8388608",
            "-march=armv8.6-a+fp16+dotprod+i8mm",
            "-D_WIN32_WINNT=0x0A00",
            "-Inative/third_party",
            "-Inative",
            str(SRC_PATH),
            "-o",
            str(EXE_PATH),
            "-ld3d11",
            "-ldxgi",
            "-ld3dcompiler",
        ]
        subprocess.run(cmd, cwd=ROOT, check=True, timeout=180)
    return EXE_PATH


def run_cpp_self_test() -> dict[str, Any]:
    exe = ensure_realign_exe()
    res = subprocess.run([str(exe), "--self-test"], cwd=ROOT, capture_output=True, text=True, check=True, timeout=90)
    return json.loads(res.stdout)


def run_cpp_bench_refine(w: int = cps.W_FULL, h: int = cps.H_FULL) -> dict[str, Any]:
    exe = ensure_realign_exe()
    res = subprocess.run(
        [str(exe), "--bench-refine", "--w", str(w), "--h", str(h)],
        cwd=ROOT,
        capture_output=True,
        text=True,
        check=True,
        timeout=90,
    )
    return json.loads(res.stdout)


def _pack_masks_bitmask(masks: dict[str, np.ndarray], h: int, w: int) -> np.ndarray:
    m = np.zeros((h, w), dtype=np.uint8)
    for key, bit in (
        ("edge_40px", 1),
        ("hud_12px", 2),
        ("small_16px", 4),
        ("menu_region", 8),
        ("menu_stroke", 16),
    ):
        arr = masks.get(key)
        if arr is not None:
            m[arr] |= np.uint8(bit)
    return m


def _rgba16f_from_rgb(img_f32: np.ndarray) -> np.ndarray:
    h, w, _ = img_f32.shape
    out = np.empty((h, w, 4), dtype=np.float16)
    out[..., :3] = img_f32[..., :3].astype(np.float16)
    out[..., 3] = np.float16(1.0)
    return out


def _stitch_crop_strip(crop_dir: Path, arms: list[tuple[str, str]], out_png: Path, cw: int, ch: int, mode: str) -> None:
    """Load dumped float32 crops from C++ and render labeled sRGB or 4x error strip."""
    fresh = np.fromfile(crop_dir / "fresh.f32", dtype=np.float32).reshape(ch, cw, 3)
    panels: list[tuple[str, np.ndarray]] = []
    for arm_key, label in arms:
        arr = np.fromfile(crop_dir / f"{arm_key}.f32", dtype=np.float32).reshape(ch, cw, 3)
        if mode == "err4x" and arm_key != "fresh":
            panels.append((f"{label} Err x4", cps.error_heatmap_u8(arr, fresh, amplify=4.0, white=cps.WHITE_SCRGB)))
        else:
            panels.append((label, cps.scrgb_to_srgb_u8(arr, white=cps.WHITE_SCRGB)))
    cps._save_labeled_strip(panels, out_png)


def _evaluate_step1_go_gate(steady: dict[str, Any], transitions: dict[str, Any]) -> dict[str, Any]:
    """Evaluate exact Step 1 Go gate at age=1 and 60 FPS for shipping, wide8, wide12, full_D_hold."""
    gate_arms = ("shipping", "wide8", "wide12", "full_D_hold")
    steady_keys = [f"fps60_s{int(spd)}_a1" for spd in cps.SPEEDS_PX_S]
    stop_key = "stop_60fps_a1"
    rev_key = "rev_60fps_a1"
    cut_key = "cut_60fps_a1"
    menu_key = "menu_60fps_a1"

    per_arm: dict[str, Any] = {}
    for arm in gate_arms:
        edge_cases = steady_keys + [stop_key, rev_key]
        src_recs = [steady[k] for k in steady_keys] + [transitions[stop_key], transitions[rev_key]]
        min_edge_ben = min(rec["arms"][arm]["edge_40px"]["benefit_pct"] for rec in src_recs)
        edge_by_case = {
            k: round(rec["arms"][arm]["edge_40px"]["benefit_pct"], 2)
            for k, rec in zip(edge_cases, src_recs)
        }

        small_recs = [rec for rec in src_recs if "small_16px" in rec["arms"][arm]]
        max_small_ratio = max(rec["arms"][arm]["small_16px"]["ratio_vs_none"] for rec in small_recs)

        hud_recs = src_recs + [transitions[menu_key]]
        max_hud_ratio = max(rec["arms"][arm]["hud_12px"]["ratio_vs_none"] for rec in hud_recs)

        cut_p99_ratio = transitions[cut_key]["arms"][arm]["whole"]["p99_ratio_vs_none"]
        menu_blk = transitions[menu_key]["arms"][arm]
        menu_p99_ratio = max(
            menu_blk["whole"]["p99_ratio_vs_none"],
            menu_blk.get("menu_region", {}).get("p99_ratio_vs_none", 0.0),
        )

        pass_edge = min_edge_ben >= 50.0
        pass_small = max_small_ratio <= 1.0 + 1e-4
        pass_hud = max_hud_ratio <= 1.0 + 1e-4
        pass_cut_menu = (cut_p99_ratio <= 1.25) and (menu_p99_ratio <= 1.25)
        per_arm[arm] = {
            "min_edge_benefit_pct": round(min_edge_ben, 2),
            "edge_benefit_by_case_pct": edge_by_case,
            "max_small16_ratio_vs_none": round(max_small_ratio, 4),
            "max_hud12_ratio_vs_none": round(max_hud_ratio, 4),
            "cut_p99_ratio_vs_none": round(cut_p99_ratio, 4),
            "menu_p99_ratio_vs_none": round(menu_p99_ratio, 4),
            "pass_edge_50pct": pass_edge,
            "pass_small16_le_none": pass_small,
            "pass_hud12_le_none": pass_hud,
            "pass_cut_menu_p99_le_125": pass_cut_menu,
            "overall_pass": pass_edge and pass_small and pass_hud and pass_cut_menu,
        }

    shipping_passes = per_arm["shipping"]["overall_pass"]
    best_wide = any(per_arm[a]["overall_pass"] for a in ("wide8", "wide12"))
    decision = (
        "step5_ready_shipping"
        if shipping_passes
        else ("propose_wide_then_step5" if best_wide else "stop_realignment_priority")
    )
    return {"decision": decision, "shipping_passes": shipping_passes, "wide_passes": best_wide, "arms": per_arm}


def build_html_report(summary: dict[str, Any], out_dir: Path) -> Path:
    """Render concise offline HTML report for Step 1 realignment evaluation."""
    gate = summary["go_gate"]
    gate_rows = []
    for arm, g in gate["arms"].items():
        badge = "PASS" if g["overall_pass"] else "FAIL"
        col = "#3fb950" if g["overall_pass"] else "#f85149"
        e = g["edge_benefit_by_case_pct"]
        gate_rows.append(
            f"<tr><td><code>{arm}</code></td>"
            f"<td>{e['fps60_s250_a1']:.1f}%</td><td>{e['fps60_s1000_a1']:.1f}%</td><td>{e['fps60_s2000_a1']:.1f}%</td>"
            f"<td>{e['stop_60fps_a1']:.1f}%</td><td>{e['rev_60fps_a1']:.1f}%</td>"
            f"<td>{g['max_small16_ratio_vs_none']:.3f}x</td><td>{g['max_hud12_ratio_vs_none']:.3f}x</td>"
            f"<td>{g['cut_p99_ratio_vs_none']:.2f}x / {g['menu_p99_ratio_vs_none']:.2f}x</td>"
            f"<td style='color:{col};font-weight:bold'>{badge}</td></tr>"
        )

    all_rows = []
    for grp_name, grp in (("steady", summary["steady"]), ("transition", summary["transitions"])):
        for cid, rec in grp.items():
            for arm in ("shipping", "wide8", "wide12", "full_D_hold"):
                if arm not in rec["arms"]:
                    continue
                m = rec["arms"][arm]
                e40 = m.get("edge_40px", m["whole"])
                sm = m.get("small_16px", {})
                hd = m.get("hud_12px", {})
                all_rows.append(
                    f"<tr><td>{grp_name}: <code>{cid}</code></td><td><code>{arm}</code></td>"
                    f"<td>{e40['benefit_pct']:.1f}%</td><td>{m['whole']['p99_ratio_vs_none']:.2f}x</td>"
                    f"<td>{sm.get('ratio_vs_none', 0.0):.3f}x</td><td>{hd.get('ratio_vs_none', 0.0):.3f}x</td>"
                    f"<td>{m.get('cpu_dx', 0)},{m.get('cpu_dy', 0)}</td><td>{m.get('gpu_flow_nonzero', 0)}</td></tr>"
                )

    flicker_rows = []
    for seq_id, sv in summary["flicker_sequences"].items():
        for arm in ("none", "shipping", "wide8", "wide12", "full_D_hold"):
            if arm not in sv["arms"]:
                continue
            fv = sv["arms"][arm]
            flicker_rows.append(
                f"<tr><td><code>{seq_id}</code></td><td><code>{arm}</code></td>"
                f"<td>{fv['mean_delta_err']:.5f}</td><td>{fv['mean_delta_p99']:.5f}</td>"
                f"<td>{fv['mean_hud_delta_err']:.5f}</td><td>{fv['mean_err_vs_fresh']:.5f}</td></tr>"
            )

    bench_rows = []
    for arm in ("shipping", "wide8", "wide12"):
        bv = summary["gpu_refine_bench"]["arms"][arm]
        bench_rows.append(
            f"<tr><td><code>{arm}</code></td>"
            f"<td>{bv['refine_ms']['p50_ms']:.3f} ms</td><td>{bv['refine_ms']['p95_ms']:.3f} ms</td>"
            f"<td>+{bv['added_refine_p50_ms']:.3f} ms</td>"
            f"<td>{bv['refine_plus_reconstruct_ms']['p50_ms']:.3f} ms</td></tr>"
        )

    imgs = [f"<div><h4>{p.name}</h4><img src='{p.name}' style='max-width:100%;border:1px solid #333'/></div>" for p in sorted(out_dir.glob("*.png"))]
    html = f"""<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>HexEn Step 1 Realignment Gate</title>
<style>
body{{font-family:Segoe UI,sans-serif;background:#11141a;color:#e6edf3;margin:24px;line-height:1.45}}
table{{border-collapse:collapse;width:100%;margin:16px 0;font-size:13px}}
th,td{{border:1px solid #2d333b;padding:6px 8px;text-align:right}}
th:first-child,td:first-child{{text-align:left}}
th{{background:#1c2129}}
code{{background:#1f242c;padding:2px 5px;border-radius:4px}}
.box{{background:#161b22;border:1px solid #30363d;border-radius:8px;padding:16px;margin:16px 0}}
</style></head><body>
<h1>HexEn Offline Realignment Study (Real Shipping C++ + HLSL)</h1>
<div class="box">
<b>Decision:</b> <code>{gate['decision']}</code> &middot;
<b>Proxy:</b> <code>{summary.get('proxy_mode', '4tap')}</code> &middot;
<b>Resolution:</b> {summary['resolution'][0]}&times;{summary['resolution'][1]} &middot;
<b>Unique NPU inferences:</b> {summary['npu_frames']} &middot;
<b>Elapsed:</b> {summary['elapsed_s']}s
</div>
<h2>1. Step 1 Go Gate (60 FPS, Edit Age = 1 Frame)</h2>
<table>
<tr><th>Arm</th><th>250 px/s</th><th>1000 px/s</th><th>2000 px/s</th><th>Stop</th><th>Reversal</th><th>&lt;16px Ratio</th><th>HUD Ratio</th><th>Cut / Menu p99</th><th>Gate</th></tr>
{''.join(gate_rows)}
</table>
<h2>2. GPU refineMotion Microbenchmark ({summary['gpu_refine_bench']['resolution'][0]}&times;{summary['gpu_refine_bench']['resolution'][1]})</h2>
<table>
<tr><th>Arm</th><th>refine p50</th><th>refine p95</th><th>Added p50 vs Shipping</th><th>refine + reconstruct p50</th></tr>
{''.join(bench_rows)}
</table>
<h2>3. Flicker Sequences: Frame-to-Frame Change in (output - fresh)</h2>
<table>
<tr><th>Sequence</th><th>Arm</th><th>Mean &Delta;|out-fresh|</th><th>p99 &Delta;|out-fresh|</th><th>HUD &Delta;|out-fresh|</th><th>Mean |out-fresh|</th></tr>
{''.join(flicker_rows)}
</table>
<h2>4. All Cases (22 / 60 / 120 FPS, Ages 1..3, Transitions)</h2>
<table>
<tr><th>Case</th><th>Arm</th><th>Edge/Whole Benefit %</th><th>Whole p99 Ratio</th><th>&lt;16px Ratio</th><th>HUD Ratio</th><th>CPU (dx,dy)</th><th>GPU Flow Tiles</th></tr>
{''.join(all_rows)}
</table>
<h2>5. Visual Comparison Strips</h2>
{''.join(imgs)}
</body></html>"""
    rpath = out_dir / "report.html"
    rpath.write_text(html, encoding="utf-8")
    return rpath


def run_study(
    out_dir: Path | None = None,
    infer_hook: Callable[[list[str], dict[str, np.ndarray], dict[str, np.ndarray], int, int, Path], dict[str, tuple[np.ndarray, np.ndarray]]] | None = None,
    resolution: tuple[int, int] = (cps.W_FULL, cps.H_FULL),
    quick_smoke: bool = False,
    proxy_mode: str = "area",
) -> dict[str, Any]:
    t0 = time.perf_counter()
    w, h = resolution
    if out_dir is None:
        out_dir = HOME / str(time.time_ns())
    out_dir.mkdir(parents=True, exist_ok=True)

    exe = ensure_realign_exe()
    self_test_info = run_cpp_self_test()
    bench_refine = run_cpp_bench_refine(w=w, h=h)

    hud_cache = cps._build_hud_template(w, h)
    menu_cache = cps._build_menu_template(w, h)

    fps_list = (60, 22) if quick_smoke else FPS_LIST
    speed_list = (250.0, 2000.0) if quick_smoke else cps.SPEEDS_PX_S
    age_list = (1, 2) if quick_smoke else AGES

    # 1. Register every unique rendered frame
    frame_specs: dict[str, dict[str, Any]] = {}

    def add_frame(key: str, shift_x: float, obj_dx: float, kind: str = "outdoor", menu: bool = False, masks: bool = False) -> str:
        if key not in frame_specs:
            frame_specs[key] = {"shift_x": float(shift_x), "obj_dx": float(obj_dx), "kind": kind, "menu": menu, "masks": masks}
        elif masks:
            frame_specs[key]["masks"] = True
        return key

    base_k = add_frame("c1_base", 0.0, 0.0, masks=True)

    steady_cases: list[dict[str, Any]] = []
    for fps in fps_list:
        for spd in speed_list:
            for age in age_list:
                # Populate needed lagged frames t=1..age
                for k_step in range(1, age + 1):
                    dx = spd * (float(k_step) / float(fps))
                    add_frame(f"c1_f{fps}_s{int(spd)}_k{k_step}", dx, dx * 1.15, masks=(k_step == age))
                prev_k = base_k if age == 1 else f"c1_f{fps}_s{int(spd)}_k{age - 1}"
                now_k = f"c1_f{fps}_s{int(spd)}_k{age}"
                steady_cases.append({
                    "id": f"fps{fps}_s{int(spd)}_a{age}",
                    "fps": fps,
                    "speed": spd,
                    "age_frames": age,
                    "age_ms": 1000.0 * age / float(fps),
                    "period_ms": 1000.0 / float(fps),
                    "edit_k": base_k,
                    "prev_k": prev_k,
                    "now_k": now_k,
                    "visual_tag": (
                        "steady_60fps_age1_2000px" if (fps == 60 and spd == 2000.0 and age == 1)
                        else ("steady_60fps_age1_1000px" if (fps == 60 and spd == 1000.0 and age == 1)
                              else ("steady_22fps_age1_1000px" if (fps == 22 and spd == 1000.0 and age == 1) else None))
                    ),
                })

    # All 60 FPS a1 cases needed for Go Gate
    if quick_smoke:
        add_frame("c1_f60_s1000_k1", 1000.0 / 60.0, 1000.0 / 60.0 * 1.15, masks=True)
        steady_cases.append({
            "id": "fps60_s1000_a1",
            "fps": 60,
            "speed": 1000.0,
            "age_frames": 1,
            "age_ms": 1000.0 / 60.0,
            "period_ms": 1000.0 / 60.0,
            "edit_k": base_k,
            "prev_k": base_k,
            "now_k": "c1_f60_s1000_k1",
            "visual_tag": "steady_60fps_age1_1000px",
        })

    # Transitions across (60, 22) FPS and ages (1..3 or 1..2)
    trans_cases: list[dict[str, Any]] = []
    cut_pre = add_frame("c2_cut_pre0", 30.0, 30.0)
    cut_post0 = add_frame("c2_cut_post0", 0.0, 0.0, kind="interior", masks=True)
    menu_pre0 = add_frame("c2_menu_pre0", 15.0, 15.0, menu=False)
    menu_post0 = add_frame("c2_menu_post0", 15.0, 15.0, menu=True, masks=True)
    pan_turn = add_frame("c2_pan_turn", 100.0, 100.0, masks=True)

    for fps in (60, 22):
        step = 1000.0 / float(fps)
        t_ages = (1, 2) if quick_smoke else AGES
        for age in t_ages:
            # 1) Hard cut
            if age == 1:
                c_ek, c_pk, c_nk = cut_pre, cut_pre, cut_post0
            else:
                c_pk = cut_post0 if age == 2 else add_frame(f"c2_cut_post1_f{fps}", step, step, kind="interior")
                c_nk = add_frame(f"c2_cut_post{age - 1}_f{fps}", (age - 1) * step, (age - 1) * step, kind="interior", masks=True)
                c_ek = cut_pre
            trans_cases.append({
                "id": f"cut_{fps}fps_a{age}",
                "kind": "hard_cut",
                "fps": fps,
                "age_frames": age,
                "age_ms": 1000.0 * age / float(fps),
                "period_ms": 1000.0 / float(fps),
                "edit_k": c_ek,
                "prev_k": c_pk,
                "now_k": c_nk,
                "visual_tag": "cut_60fps_age1" if (fps == 60 and age == 1) else None,
            })

            # 2) Menu pop-up
            m_ek = menu_pre0
            m_pk = menu_pre0 if age == 1 else menu_post0
            m_nk = menu_post0
            trans_cases.append({
                "id": f"menu_{fps}fps_a{age}",
                "kind": "menu_popup",
                "fps": fps,
                "age_frames": age,
                "age_ms": 1000.0 * age / float(fps),
                "period_ms": 1000.0 / float(fps),
                "edit_k": m_ek,
                "prev_k": m_pk,
                "now_k": m_nk,
                "visual_tag": "menu_60fps_age1" if (fps == 60 and age == 1) else None,
            })

            # 3) Sudden stop (+1000 px/s -> 0)
            s_a1 = add_frame(f"c2_stop_{fps}_a1_src", 100.0 - 0.30 * step, 100.0 - 0.30 * step)
            s_ek = s_a1 if age == 1 else add_frame(f"c2_stop_{fps}_a{age}_src", 100.0 - (age - 0.70) * step, 100.0 - (age - 0.70) * step)
            trans_cases.append({
                "id": f"stop_{fps}fps_a{age}",
                "kind": "stop",
                "fps": fps,
                "age_frames": age,
                "age_ms": 1000.0 * age / float(fps),
                "period_ms": 1000.0 / float(fps),
                "edit_k": s_ek,
                "prev_k": s_a1,
                "now_k": pan_turn,
                "visual_tag": "stop_60fps_age1" if (fps == 60 and age == 1) else None,
            })

            # 4) Sudden reversal (+1000 px/s -> -1000 px/s)
            r_src1 = add_frame(f"c2_rev_{fps}_a1_src", 100.0 - 0.25 * step, 100.0 - 0.25 * step)
            r_now = add_frame(f"c2_rev_{fps}_now", 100.0 - 0.75 * step, 100.0 - 0.75 * step, masks=True)
            r_ek = r_src1 if age == 1 else add_frame(f"c2_rev_{fps}_a{age}_src", 100.0 - (age - 0.75) * step, 100.0 - (age - 0.75) * step)
            trans_cases.append({
                "id": f"rev_{fps}fps_a{age}",
                "kind": "reversal",
                "fps": fps,
                "age_frames": age,
                "age_ms": 1000.0 * age / float(fps),
                "period_ms": 1000.0 / float(fps),
                "edit_k": r_ek,
                "prev_k": r_src1,
                "now_k": r_now,
                "visual_tag": "rev_60fps_age1" if (fps == 60 and age == 1) else None,
            })

    # Flicker sequences
    seq_defs: dict[str, list[dict[str, Any]]] = {}
    n_seq = 5 if quick_smoke else 11
    for spd in (250.0, 1000.0):
        fkeys = []
        for idx in range(n_seq):
            dx = spd * (float(idx) / 60.0)
            fkeys.append(add_frame(f"seq60_s{int(spd)}_{idx:02d}", dx, dx * 1.15, masks=True))
        for age in ((1, 2) if quick_smoke else AGES):
            steps = []
            for idx in range(age, n_seq):
                steps.append({
                    "now_k": fkeys[idx],
                    "edit_k": fkeys[idx - age],
                    "prev_k": fkeys[idx - 1],
                    "age_frames": age,
                    "age_ms": 1000.0 * age / 60.0,
                    "period_ms": 1000.0 / 60.0,
                    "prev_stamp_ms": 100.0 + (idx - 1) * (1000.0 / 60.0),
                    "now_stamp_ms": 100.0 + idx * (1000.0 / 60.0),
                })
            seq_defs[f"seq_60fps_{int(spd)}_a{age}"] = steps

    # Recorded Clair Obscur trace: compare age=1 best case vs causal contended async (~2.5f lag)
    n_clair = 8 if quick_smoke else 16
    cadence_rows = cps.load_recorded_cadence(count=n_clair)
    t_disps: list[float] = []
    t_cum = 0.0
    clair_keys: list[str] = []
    for idx, row in enumerate(cadence_rows):
        if idx > 0:
            t_cum += row["between_presents_ms"]
        t_disps.append(t_cum)
        dx = 250.0 * (t_cum / 1000.0)
        clair_keys.append(add_frame(f"clair_{idx:02d}", dx, dx * 1.15, masks=True))
    t_caps = [td - 8.33 for td in t_disps]

    # Causal contended schedule (same formula as audited Clip 3)
    latched_src = 0
    busy_until = t_caps[0] + 16.5
    pending_src = 1 if n_clair > 1 else -1
    ready_t = (t_caps[1] + 16.5 + cadence_rows[1]["until_displayed_ms"]) if pending_src >= 0 else 1e9
    contended_srcs: list[int] = []
    for idx in range(n_clair):
        t_now = t_disps[idx]
        while pending_src >= 0 and ready_t <= t_now:
            ps = pending_src
            latched_src = ps
            busy_until = max(busy_until, t_caps[ps]) + 16.5
            nxt = next((j for j, tc in enumerate(t_caps) if tc >= busy_until and j > ps), -1)
            pending_src = nxt
            ready_t = (t_caps[nxt] + 16.5 + cadence_rows[nxt]["until_displayed_ms"]) if nxt >= 0 else 1e9
        contended_srcs.append(latched_src)

    seq_defs["seq_clair_age1_best"] = [
        {
            "now_k": clair_keys[i],
            "edit_k": clair_keys[i - 1],
            "prev_k": clair_keys[i - 1],
            "age_frames": 1,
            "age_ms": t_disps[i] - t_caps[i - 1],
            "period_ms": cadence_rows[i]["between_presents_ms"],
            "prev_stamp_ms": 100.0 + t_disps[i - 1],
            "now_stamp_ms": 100.0 + t_disps[i],
        }
        for i in range(1, n_clair)
    ]
    seq_defs["seq_clair_contended"] = [
        {
            "now_k": clair_keys[i],
            "edit_k": clair_keys[contended_srcs[i]],
            "prev_k": clair_keys[i - 1],
            "age_frames": max(1, i - contended_srcs[i]),
            "age_ms": t_disps[i] - t_caps[contended_srcs[i]],
            "period_ms": cadence_rows[i]["between_presents_ms"],
            "prev_stamp_ms": 100.0 + t_disps[i - 1],
            "now_stamp_ms": 100.0 + t_disps[i],
        }
        for i in range(1, n_clair)
    ]

    # 2. Generate proxies & run batched real Hexagon V81 Preset B inference
    keys = list(frame_specs.keys())
    print(f"[1/4] Proxies ({proxy_mode}) & Hexagon V81 Preset B ({len(keys)} frames)...", flush=True)
    proxies_320: dict[str, np.ndarray] = {}
    proxies_384: dict[str, np.ndarray] = {}
    area_cache: dict[tuple[int, int, int, int], tuple[np.ndarray, np.ndarray]] = {}
    for k in keys:
        sp = frame_specs[k]
        img, _ = cps.render_hdr_scene(
            sp["shift_x"], sp["obj_dx"], sp["kind"], hud_cache, menu_cache, with_menu=sp["menu"], need_masks=False, w=w, h=h
        )
        if proxy_mode == "area":
            proxies_320[k] = downsample_proxy_area_hdr(img, 320, 192, white=cps.WHITE_SCRGB, proj_cache=area_cache)
            proxies_384[k] = downsample_proxy_area_hdr(img, 384, 224, white=cps.WHITE_SCRGB, proj_cache=area_cache)
        else:
            proxies_320[k] = cps.downsample_proxy_hdr(img, 320, 192, white=cps.WHITE_SCRGB)
            proxies_384[k] = cps.downsample_proxy_hdr(img, 384, 224, white=cps.WHITE_SCRGB)
        del img
    gc.collect()

    runner = infer_hook or cps.PresetBHexagonRunner().infer_batch
    npu_results = runner(keys, proxies_320, proxies_384, w, h, out_dir / "npu_logs")
    print(f"[1/4] NPU complete ({time.perf_counter() - t0:.1f}s)", flush=True)

    # Identify unique edit sources needing full_D_hold planes
    hold_keys = sorted({
        *(c["edit_k"] for c in steady_cases),
        *(c["edit_k"] for c in trans_cases),
        *(s["edit_k"] for steps in seq_defs.values() for s in steps),
    })

    crop_edge = (
        max(0, int(w * 0.42 - 80)),
        max(0, int(h * 0.24 - 24)),
        min(w, max(0, int(w * 0.42 - 80)) + 384),
        min(h, max(0, int(h * 0.24 - 24)) + 384),
    )
    crop_hud = (48, 36, min(w, 432), min(h, 420))
    crop_menu = (max(0, w // 2 - 256), max(0, h // 2 - 256), min(w, w // 2 + 256), min(h, h // 2 + 256))

    steady_out: dict[str, Any] = {}
    trans_out: dict[str, Any] = {}
    flicker_out: dict[str, Any] = {}

    with tempfile.TemporaryDirectory(dir=out_dir) as tmp_str:
        tmp_dir = Path(tmp_str)
        grid_dir = tmp_dir / "grids"
        hold_dir = tmp_dir / "hold"
        crop_dir = tmp_dir / "crops"
        grid_dir.mkdir()
        hold_dir.mkdir()
        crop_dir.mkdir()

        # Persist 1 MB proxy/edit f32 files once per unique key
        proxy_files: dict[str, str] = {}
        edit_files: dict[str, str] = {}
        for k in keys:
            p384, e384 = npu_results[k]
            pf = grid_dir / f"{k}_p.f32"
            ef = grid_dir / f"{k}_e.f32"
            p384.astype(np.float32, copy=False).tofile(pf)
            e384.astype(np.float32, copy=False).tofile(ef)
            proxy_files[k] = str(pf)
            edit_files[k] = str(ef)

        # Persist full_D_hold RGBA16F (P, alpha) files for hold_keys
        hold_files: dict[str, str] = {}
        for hk in hold_keys:
            sp = frame_specs[hk]
            b_h, _ = cps.render_hdr_scene(
                sp["shift_x"], sp["obj_dx"], sp["kind"], hud_cache, menu_cache, with_menu=sp["menu"], need_masks=False, w=w, h=h
            )
            r_h = cps.reconstruct_hdr(b_h, npu_results[hk][1], npu_results[hk][0])
            p_f16, a_f16 = cps.prepare_plane_buffers(b_h, r_h, w, h, encoding="D")
            pa = np.empty((h, w, 4), dtype=np.float16)
            pa[..., :3] = p_f16
            pa[..., 3] = a_f16
            hf = hold_dir / f"{hk}.f16"
            pa.tofile(hf)
            hold_files[hk] = str(hf)
            del b_h, r_h, p_f16, a_f16, pa
        gc.collect()

        slot_base = str(tmp_dir / "slot_base.f16")
        slot_mask = str(tmp_dir / "slot_mask.u8")
        proc = subprocess.Popen(
            [str(exe), "--server"],
            cwd=ROOT,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        assert proc.stdin is not None and proc.stdout is not None

        rendered_now_cache: dict[str, tuple[np.ndarray, dict[str, np.ndarray]]] = {}

        def eval_case(req_base: dict[str, Any], now_k: str) -> dict[str, Any]:
            if now_k not in rendered_now_cache:
                # Keep at most 1 current base+masks in cache cleanly
                rendered_now_cache.clear()
                sp = frame_specs[now_k]
                img, msk = cps.render_hdr_scene(
                    sp["shift_x"], sp["obj_dx"], sp["kind"], hud_cache, menu_cache, with_menu=sp["menu"], need_masks=True, w=w, h=h
                )
                rendered_now_cache[now_k] = (img, msk)
            img, msk = rendered_now_cache[now_k]
            _rgba16f_from_rgb(img).tofile(slot_base)
            _pack_masks_bitmask(msk, h, w).tofile(slot_mask)
            payload = {
                "op": "eval",
                "w": w,
                "h": h,
                "white": cps.WHITE_SCRGB,
                "base_now_path": slot_base,
                "mask_path": slot_mask,
                "fresh_proxy_path": proxy_files[now_k],
                "fresh_edit_path": edit_files[now_k],
                "upload_fresh_compact": (proxy_mode == "area"),
                **req_base,
            }
            proc.stdin.write(json.dumps(payload) + "\n")
            proc.stdin.flush()
            line = proc.stdout.readline()
            if not line:
                err_txt = proc.stderr.read() if proc.stderr else ""
                raise RuntimeError(f"realign_replay server exited unexpectedly: {err_txt}")
            rsp = json.loads(line)
            if rsp.get("status") != "ok":
                raise RuntimeError(f"realign_replay eval error: {rsp}")
            return rsp

        try:
            print(f"[2/4] Steady & Transition C++/HLSL GPU replay ({len(steady_cases) + len(trans_cases)} cases)...", flush=True)
            vis_arms_edge = [
                ("fresh", "Fresh"),
                ("none", "NoCorr"),
                ("shipping", "Ship(+-4)"),
                ("wide8", "Wide(+-8)"),
                ("wide12", "Wide(+-12)"),
                ("full_D_hold", "Hold D"),
            ]
            for c in steady_cases:
                vtag = c["visual_tag"]
                c_sub_dir = (crop_dir / vtag) if vtag else None
                req = {
                    "edit_proxy_path": proxy_files[c["edit_k"]],
                    "edit_edit_path": edit_files[c["edit_k"]],
                    "last_proxy_path": proxy_files[c["prev_k"]],
                    "hold_path": hold_files[c["edit_k"]],
                    "age_frames": c["age_frames"],
                    "age_ms": c["age_ms"],
                    "period_ms": c["period_ms"],
                    "identity_age1": (c["age_frames"] == 1),
                    "seq_group": "",
                }
                if c_sub_dir is not None:
                    req["crop"] = list(crop_edge)
                    req["crop_dir"] = str(c_sub_dir)
                rsp = eval_case(req, c["now_k"])
                steady_out[c["id"]] = {
                    **{k: c[k] for k in ("fps", "speed", "age_frames", "age_ms")},
                    "arms": rsp["arms"],
                }
                if c_sub_dir is not None:
                    cw = crop_edge[2] - crop_edge[0]
                    ch = crop_edge[3] - crop_edge[1]
                    _stitch_crop_strip(c_sub_dir, vis_arms_edge, out_dir / f"{vtag}_rgb.png", cw, ch, "rgb")
                    _stitch_crop_strip(c_sub_dir, vis_arms_edge, out_dir / f"{vtag}_err4x.png", cw, ch, "err4x")
                    if c["id"] == "fps60_s1000_a1":
                        # Also capture HUD + <16 px visual strip at 60 FPS a1
                        req_hud = {**req, "crop": list(crop_hud), "crop_dir": str(crop_dir / "hud_60fps_age1")}
                        eval_case(req_hud, c["now_k"])
                        _stitch_crop_strip(
                            crop_dir / "hud_60fps_age1",
                            vis_arms_edge,
                            out_dir / "hud_60fps_age1_err4x.png",
                            crop_hud[2] - crop_hud[0],
                            crop_hud[3] - crop_hud[1],
                            "err4x",
                        )

            for c in trans_cases:
                vtag = c["visual_tag"]
                c_sub_dir = (crop_dir / vtag) if vtag else None
                crop_box = crop_menu if c["kind"] in ("hard_cut", "menu_popup") else crop_edge
                req = {
                    "edit_proxy_path": proxy_files[c["edit_k"]],
                    "edit_edit_path": edit_files[c["edit_k"]],
                    "last_proxy_path": proxy_files[c["prev_k"]],
                    "hold_path": hold_files[c["edit_k"]],
                    "age_frames": c["age_frames"],
                    "age_ms": c["age_ms"],
                    "period_ms": c["period_ms"],
                    "identity_age1": (c["age_frames"] == 1),
                    "seq_group": "",
                }
                if c_sub_dir is not None:
                    req["crop"] = list(crop_box)
                    req["crop_dir"] = str(c_sub_dir)
                rsp = eval_case(req, c["now_k"])
                trans_out[c["id"]] = {
                    **{k: c[k] for k in ("kind", "fps", "age_frames", "age_ms")},
                    "arms": rsp["arms"],
                }
                if c_sub_dir is not None:
                    cw = crop_box[2] - crop_box[0]
                    ch = crop_box[3] - crop_box[1]
                    _stitch_crop_strip(c_sub_dir, vis_arms_edge, out_dir / f"{vtag}_err4x.png", cw, ch, "err4x")

            print(f"[3/4] Flicker sequences Delta(output - fresh) ({len(seq_defs)} sequences)...", flush=True)
            for seq_id, steps in seq_defs.items():
                arm_d_err: dict[str, list[float]] = {}
                arm_d_p99: dict[str, list[float]] = {}
                arm_d_hud: dict[str, list[float]] = {}
                arm_err_fresh: dict[str, list[float]] = {}
                for step in steps:
                    rsp = eval_case(
                        {
                            "edit_proxy_path": proxy_files[step["edit_k"]],
                            "edit_edit_path": edit_files[step["edit_k"]],
                            "last_proxy_path": proxy_files[step["prev_k"]],
                            "hold_path": hold_files[step["edit_k"]],
                            "age_frames": step["age_frames"],
                            "age_ms": step["age_ms"],
                            "period_ms": step["period_ms"],
                            "identity_age1": (step["age_frames"] == 1),
                            "seq_group": seq_id,
                            "prev_stamp_ms": step["prev_stamp_ms"],
                            "now_stamp_ms": step["now_stamp_ms"],
                        },
                        step["now_k"],
                    )
                    for arm, am in rsp["arms"].items():
                        arm_err_fresh.setdefault(arm, []).append(am["whole"]["mae"])
                    for arm, fm in rsp.get("flicker", {}).items():
                        if fm.get("valid"):
                            arm_d_err.setdefault(arm, []).append(fm["mae"])
                            arm_d_p99.setdefault(arm, []).append(fm["p99"])
                            arm_d_hud.setdefault(arm, []).append(fm["hud_mae"])

                seq_summary = {}
                for arm in arm_d_err:
                    seq_summary[arm] = {
                        "mean_delta_err": round(float(np.mean(arm_d_err[arm])), 5),
                        "mean_delta_p99": round(float(np.mean(arm_d_p99[arm])), 5),
                        "mean_hud_delta_err": round(float(np.mean(arm_d_hud[arm])), 5),
                        "mean_err_vs_fresh": round(float(np.mean(arm_err_fresh[arm])), 5),
                    }
                flicker_out[seq_id] = {"steps": len(steps), "arms": seq_summary}

            proc.stdin.write('{"op":"quit"}\n')
            proc.stdin.flush()
            proc.communicate(timeout=15)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()

    print(f"[4/4] Report & Go/No-Go gate ({time.perf_counter() - t0:.1f}s)...", flush=True)
    go_gate = _evaluate_step1_go_gate(steady_out, trans_out)
    summary = {
        "schema": 1,
        "proxy_mode": proxy_mode,
        "resolution": [w, h],
        "white_nits": cps.WHITE_NITS,
        "white_scrgb": cps.WHITE_SCRGB,
        "npu_frames": len(keys),
        "elapsed_s": round(time.perf_counter() - t0, 2),
        "self_test": self_test_info,
        "gpu_refine_bench": bench_refine,
        "go_gate": go_gate,
        "steady": steady_out,
        "transitions": trans_out,
        "flicker_sequences": flicker_out,
        "clair_contended_lags": [max(1, i - contended_srcs[i]) for i in range(n_clair)],
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2, allow_nan=False), encoding="utf-8")
    rpath = build_html_report(summary, out_dir)
    summary["report_html"] = str(rpath)
    summary["summary_json"] = str(out_dir / "summary.json")
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--quick-smoke", action="store_true")
    ap.add_argument("--proxy", choices=("area", "4tap"), default="area")
    args = ap.parse_args()
    s = run_study(out_dir=args.out, quick_smoke=args.quick_smoke, proxy_mode=args.proxy)
    print(f"Report: {s['report_html']}")
    print(f"Summary: {s['summary_json']}")
    print("Go/No-Go:", json.dumps(s["go_gate"]["decision"]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
