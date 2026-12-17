"""Generate a reproducible implementer handoff snapshot for HexEn.

Inspects the local checkout, Git status, host dependencies/QAIRT runtime, installed
`models/` bundles, and optional local `results/fidelity_v1` benchmark caches, emitting
only repo-relative paths (zero personal user-profile paths) as Markdown or JSON.

Usage:
  python -m scripts.handoff_report
  python -m scripts.handoff_report --markdown --out results\\HANDOFF_R10_IMPLEMENTER.md
  python -m scripts.handoff_report --json
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))


def _git_info() -> dict:
    if not (ROOT / ".git").exists() or not shutil.which("git"):
        return {"available": False}
    try:
        branch = subprocess.check_output(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"], cwd=ROOT, text=True
        ).strip()
        head = subprocess.check_output(
            ["git", "log", "-1", "--format=%h %s"], cwd=ROOT, text=True
        ).strip()
        status_lines = [
            line for line in subprocess.check_output(
                ["git", "status", "--short"], cwd=ROOT, text=True
            ).splitlines()
            if line.strip()
        ]
        return {
            "available": True,
            "branch": branch,
            "head": head,
            "dirty_entries": len(status_lines),
        }
    except Exception as exc:
        return {"available": False, "error": str(exc)}


def _host_dependencies() -> list[dict]:
    try:
        from nrprobe.dependency_check import check_all_dependencies

        rows = []
        for item in check_all_dependencies(mode="full"):
            rows.append({
                "key": item.key,
                "label": item.label,
                "status": item.status,
                "found": item.detected,
                "required": item.recommended or item.minimum,
            })
        return rows
    except Exception as exc:
        return [{"key": "audit", "label": "Dependency audit", "status": "warn", "found": str(exc), "required": ""}]


def _installed_bundles() -> list[dict]:
    models_dir = ROOT / "models"
    if not models_dir.is_dir():
        return []
    out: list[dict] = []
    for d in sorted(models_dir.iterdir()):
        if not d.is_dir():
            continue
        ctx = d / "context" / "context.bin"
        manifest_path = d / "unified_manifest.json"
        if not ctx.is_file() or not manifest_path.is_file():
            continue
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        graphs = []
        for g in manifest.get("graphs", []):
            graphs.append({
                "name": g.get("name"),
                "field": g.get("field"),
                "schedule": g.get("schedule"),
                "partition_graphs": g.get("partition_graphs"),
                "nodes": g.get("nodes"),
            })
        bench_summary = {}
        bench_path = d / "bench.json"
        if bench_path.is_file():
            bench = json.loads(bench_path.read_text(encoding="utf-8"))
            for gname, rec in bench.get("graphs", {}).items():
                if gname.startswith("g_") and "_p" not in gname and isinstance(rec.get("qnn_ms"), dict):
                    bench_summary[gname] = round(float(rec["qnn_ms"].get("median", 0.0)), 3)
            for cname, rec in bench.get("chains", {}).items():
                if isinstance(rec.get("total_ms"), dict):
                    bench_summary[cname] = round(float(rec["total_ms"].get("median", 0.0)), 3)
        out.append({
            "rel_path": f"models/{d.name}",
            "preset": manifest.get("preset"),
            "profile": manifest.get("profile"),
            "attention": manifest.get("attention", "stock"),
            "context_mib": round(ctx.stat().st_size / (1024 * 1024), 2),
            "preset_count": len(manifest.get("presets", [])),
            "graphs": graphs,
            "bench_median_ms": bench_summary,
        })
    return out


def _local_lab_summary() -> dict:
    lab = ROOT / "results" / "fidelity_v1"
    if not lab.is_dir():
        return {"present": False}
    controls_dir = lab / "cliff" / "controls"
    controls = sorted(p.name for p in controls_dir.iterdir() if p.is_dir()) if controls_dir.is_dir() else []
    dragonfly_dir = lab / "compiler-profile" / "dragonfly"
    ranker_eval = None
    ranker_path = dragonfly_dir / "ranker_eval.json"
    if ranker_path.is_file():
        raw_rank = json.loads(ranker_path.read_text(encoding="utf-8"))
        ranker_eval = raw_rank.get("overall", raw_rank)
    a640_report = None
    a640_path = dragonfly_dir / "a640" / "latest_comparison.json"
    if a640_path.is_file():
        raw = json.loads(a640_path.read_text(encoding="utf-8"))
        a640_report = {
            arm: {
                "median_ms": rec.get("median_ms"),
                "spill_MiB": rec.get("spill_MiB"),
                "gain_pct": rec.get("gain_pct"),
                "decision": rec.get("decision"),
            }
            for arm, rec in raw.get("vs_stock", {}).items()
        }
    return {
        "present": True,
        "controls": controls,
        "optrace_8way_html": (dragonfly_dir / "optrace_8way.html").is_file(),
        "ranker_eval": ranker_eval,
        "a640_o3edges": a640_report,
    }


def _portable_build_info() -> dict | None:
    p = ROOT / "bin" / "BUILD_INFO.json"
    if not p.is_file():
        return None
    return json.loads(p.read_text(encoding="utf-8"))


def collect_handoff_state() -> dict:
    """Collect a zero-personal-path snapshot of repo, runtime, bundles, and verification commands."""
    return {
        "generated_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "git": _git_info(),
        "portable_build_info": _portable_build_info(),
        "dependencies": _host_dependencies(),
        "installed_bundles": _installed_bundles(),
        "local_lab": _local_lab_summary(),
        "commands": {
            "unit_tests": ".\\.venv\\Scripts\\python.exe -B -m unittest discover -s tests -v",
            "project_health": ".\\.venv\\Scripts\\python.exe -B -m scripts.verify_project_health",
            "dep_check": ".\\.venv\\Scripts\\python.exe -m scripts.check_dependencies",
            "lint_bundle": ".\\.venv\\Scripts\\python.exe -m scripts.dragonfly_v81 --lint models\\dlss5_preseta_unified",
            "build_portable": ".\\.venv\\Scripts\\python.exe -m scripts.build_portable_dist --rebuild-native --zip",
            "convert_preseta": ".\\.venv\\Scripts\\python.exe -m scripts.convert_dlss5_weights --weights <path-to-nvngx_dlssnr.dll> --preset preset-a",
            "convert_presetb": ".\\.venv\\Scripts\\python.exe -m scripts.convert_dlss5_weights --weights <path-to-nvngx_dlssnr.dll> --preset preset-b",
            "bench_bundle": ".\\results\\teacher_hexagon_v35\\teacher_v35_unified_bench.exe models\\dlss5_preseta_unified --bench-multi 25",
            "paired_replay_b512": ".\\.venv\\Scripts\\python.exe -m scripts.gap_replay --control b512-o3 --frames-list <frames.txt> --calls 24 --rounds 4",
        },
    }


def render_markdown(state: dict) -> str:
    lines = [
        "# HexEn Implementer Handoff Snapshot",
        "",
        f"- **Generated (UTC)**: `{state['generated_utc']}`",
    ]
    git = state["git"]
    if git.get("available"):
        lines.append(f"- **Git**: `{git['branch']}` @ `{git['head']}` (`{git['dirty_entries']}` modified/untracked entries)")
    lines.extend(["", "## Host Runtime & Toolchain", "", "| Check | Status | Found | Required |", "|---|---|---|---|"])
    for dep in state["dependencies"]:
        lines.append(f"| {dep['label']} | `{dep['status']}` | `{dep['found']}` | `{dep['required']}` |")

    lines.extend(["", "## Installed Local Bundles (`models/`)", ""])
    if not state["installed_bundles"]:
        lines.append("_No compiled bundles present under `models/`._")
    else:
        for b in state["installed_bundles"]:
            lines.append(
                f"### `{b['rel_path']}` (`{b['preset']}`, `{b['profile']}`, `{b['attention']}`, `{b['context_mib']:.2f} MiB`, `{b['preset_count']}` presets)"
            )
            for g in b["graphs"]:
                parts = f", partitioned `{len(g['partition_graphs'])}` stages" if g.get("partition_graphs") else ""
                sched = f", schedule `{g['schedule']}`" if g.get("schedule") else ""
                ms = b["bench_median_ms"].get(g["name"])
                ms_s = f", bench `{ms:.3f} ms`" if ms is not None else ""
                lines.append(f"- `{g['name']}` (`{g['field']}`, `{g['nodes']}` nodes{sched}{parts}{ms_s})")
            lines.append("")

    lab = state["local_lab"]
    lines.extend(["## Local Benchmark & Optrace Lab (`results/fidelity_v1`)", ""])
    if not lab.get("present"):
        lines.append("_Private `results/fidelity_v1` lab cache not present in this checkout._")
    else:
        lines.append(f"- **Cached controls**: `{', '.join(lab['controls']) or 'none'}`")
        lines.append(f"- **8-way signed Optrace report**: `{'present' if lab.get('optrace_8way_html') else 'missing'}`")
        if lab.get("ranker_eval"):
            reval = lab["ranker_eval"]
            lines.append(
                f"- **Dragonfly V81 ranker calibration**: Spearman `{reval.get('dragonfly_spearman')}`, "
                f"concordance `{reval.get('dragonfly_concordance')}` (n=`{reval.get('count')}`)"
            )
        if lab.get("a640_o3edges"):
            lines.append("- **A640 heterogeneous `O=3` boundary + `O=2` interior tournament**:")
            for arm, rec in lab["a640_o3edges"].items():
                ms = rec.get("median_ms")
                ms_s = f"{ms:.3f} ms" if isinstance(ms, (int, float)) else str(ms)
                gain = rec.get("gain_pct")
                gain_s = f" ({gain:+.2f}%)" if isinstance(gain, (int, float)) else ""
                lines.append(f"  - `{arm}`: `{ms_s}`{gain_s}, spill `{rec.get('spill_MiB')}` MiB (`{rec.get('decision')}`)")

    lines.extend(["", "## Standard Implementer Verification & Benchmark Commands", "", "```powershell"])
    for key, cmd in state["commands"].items():
        lines.append(f"# {key}")
        lines.append(cmd)
    lines.append("```")
    lines.append("")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--json", action="store_true", help="Print machine-readable JSON snapshot")
    ap.add_argument("--markdown", action="store_true", help="Print Markdown handoff snapshot (default)")
    ap.add_argument("--out", type=Path, default=None, help="Optional output file path")
    args = ap.parse_args(argv)

    state = collect_handoff_state()
    text = json.dumps(state, indent=2) + "\n" if args.json else render_markdown(state)
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(text, encoding="utf-8")
    else:
        print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
