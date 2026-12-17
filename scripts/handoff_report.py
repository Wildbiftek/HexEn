"""Generate a reproducible implementer handoff snapshot for HexEn.

Inspects the local checkout, Git status, host dependencies/QAIRT runtime, installed
`models/` bundles, and optional local `results/fidelity_v1` benchmark caches, emitting
only repo-relative paths (zero personal user-profile paths) as Markdown or JSON.

Usage:
  python -m scripts.handoff_report
  python -m scripts.handoff_report --archive --agent antigravity --note "Summary of session"
  python -m scripts.handoff_report --backup-root
  python -m scripts.handoff_report --ingest path\\to\\handoff.md --agent codex
  python -m scripts.handoff_report --list
  python -m scripts.handoff_report --verify-archive
  python -m scripts.handoff_report --json
"""
from __future__ import annotations

import argparse
from contextlib import contextmanager
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT) not in sys.path:
    sys.path.insert(0, str(ROOT))

HANDOFF_ARCHIVE_DIR = ROOT / "results" / "handoffs"
INDEX_SCHEMA_VERSION = 1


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


def _git_short_sha(root: Path = ROOT) -> str:
    if not (root / ".git").exists() or not shutil.which("git"):
        return "nogit"
    try:
        return subprocess.check_output(
            ["git", "rev-parse", "--short=7", "HEAD"], cwd=root, text=True
        ).strip() or "nogit"
    except Exception:
        return "nogit"


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _atomic_write_bytes(path: Path, data: bytes) -> str:
    """Write bytes transactionally: temp file -> flush + fsync -> SHA-256 readback -> os.replace."""
    path.parent.mkdir(parents=True, exist_ok=True)
    expected = _sha256_bytes(data)
    tmp = path.parent / f".{path.name}.tmp.{os.getpid()}.{uuid.uuid4().hex[:8]}"
    try:
        with open(tmp, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        actual = _sha256_bytes(tmp.read_bytes())
        if actual != expected:
            raise IOError(f"Atomic write checksum mismatch for {path.name}: {actual} != {expected}")
        os.replace(tmp, path)
    except Exception:
        try:
            tmp.unlink(missing_ok=True)
        except OSError:
            pass
        raise
    return expected


@contextmanager
def _archive_lock(archive_dir: Path, timeout_s: float = 15.0):
    """Acquire an exclusive lockfile inside `archive_dir` to serialize concurrent agents."""
    archive_dir.mkdir(parents=True, exist_ok=True)
    lock_path = archive_dir / ".archive.lock"
    deadline = time.monotonic() + timeout_s
    fd = None
    while True:
        try:
            fd = os.open(str(lock_path), os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            os.write(fd, f"pid={os.getpid()} utc={datetime.now(timezone.utc).isoformat()}\n".encode("utf-8"))
            os.fsync(fd)
            os.close(fd)
            fd = None
            break
        except FileExistsError:
            # Recover stale lockfile older than 120 seconds.
            try:
                if time.time() - lock_path.stat().st_mtime > 120.0:
                    lock_path.unlink(missing_ok=True)
                    continue
            except OSError:
                pass
            if time.monotonic() >= deadline:
                raise TimeoutError(f"Timed out waiting for handoff archive lock: {lock_path}")
            time.sleep(0.05)
    try:
        yield lock_path
    finally:
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass
        try:
            lock_path.unlink(missing_ok=True)
        except OSError:
            pass


def _load_index(archive_dir: Path) -> dict:
    idx_path = archive_dir / "index.json"
    if not idx_path.is_file():
        return {
            "schema_version": INDEX_SCHEMA_VERSION,
            "archive_dir": "results/handoffs",
            "latest_version": 0,
            "latest_md": None,
            "entries": [],
        }
    data = json.loads(idx_path.read_text(encoding="utf-8"))
    if not isinstance(data.get("entries"), list):
        raise ValueError(f"Corrupt handoff index: {idx_path}")
    return data


def _commit_archive_entry(
    md_bytes: bytes,
    *,
    archive_dir: Path = HANDOFF_ARCHIVE_DIR,
    sidecar_obj: dict | None = None,
    agent: str = "unknown",
    source: str = "generated",
    note: str = "",
    force: bool = False,
    root: Path = ROOT,
) -> dict:
    """Transactionally archive one immutable versioned handoff under `archive_dir`."""
    sha = _sha256_bytes(md_bytes)
    with _archive_lock(archive_dir):
        index = _load_index(archive_dir)
        entries = index["entries"]
        if not force and entries and entries[-1].get("sha256") == sha:
            latest = dict(entries[-1])
            latest["deduplicated"] = True
            return latest

        next_ver = int(index.get("latest_version", 0)) + 1
        tag = f"v{next_ver:04d}"
        now_utc = datetime.now(timezone.utc)
        stamp = now_utc.strftime("%Y%m%dT%H%M%SZ")
        short_sha = _git_short_sha(root)
        stem = f"handoff_{tag}_{stamp}_{short_sha}"
        md_name = f"{stem}.md"
        md_path = archive_dir / md_name
        if md_path.exists():
            stem = f"{stem}_{uuid.uuid4().hex[:6]}"
            md_name = f"{stem}.md"
            md_path = archive_dir / md_name

        # 1. Atomically write immutable versioned Markdown payload (fsync + SHA-256 readback).
        written_sha = _atomic_write_bytes(md_path, md_bytes)

        # 2. Atomically write sidecar JSON metadata/snapshot.
        sidecar_name = f"{stem}.json" if sidecar_obj is not None else f"{stem}.meta.json"
        meta_payload = sidecar_obj if sidecar_obj is not None else {
            "version": next_ver,
            "tag": tag,
            "md_file": md_name,
            "sha256": written_sha,
            "bytes": len(md_bytes),
            "created_utc": now_utc.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "git_head": short_sha,
            "agent": agent,
            "source": source,
            "note": note,
        }
        sidecar_bytes = (json.dumps(meta_payload, indent=2) + "\n").encode("utf-8")
        sidecar_sha = _atomic_write_bytes(archive_dir / sidecar_name, sidecar_bytes)

        entry = {
            "version": next_ver,
            "tag": tag,
            "md_file": md_name,
            "sidecar_file": sidecar_name,
            "sha256": written_sha,
            "sidecar_sha256": sidecar_sha,
            "bytes": len(md_bytes),
            "created_utc": now_utc.strftime("%Y-%m-%dT%H:%M:%SZ"),
            "git_head": short_sha,
            "agent": agent,
            "source": source,
            "note": note,
        }
        entries.append(entry)
        index["schema_version"] = INDEX_SCHEMA_VERSION
        index["latest_version"] = next_ver
        index["latest_md"] = md_name

        # 3. Atomically commit index.json and LATEST pointers only after immutable payload is durable.
        _atomic_write_bytes(archive_dir / "index.json", (json.dumps(index, indent=2) + "\n").encode("utf-8"))
        _atomic_write_bytes(archive_dir / "LATEST.md", md_bytes)
        if sidecar_obj is not None:
            _atomic_write_bytes(archive_dir / "LATEST.json", sidecar_bytes)

        out = dict(entry)
        out["deduplicated"] = False
        return out


def ingest_handoff_file(
    src_path: Path,
    *,
    archive_dir: Path = HANDOFF_ARCHIVE_DIR,
    agent: str = "external",
    note: str = "",
    remove_source: bool = False,
    force: bool = False,
    root: Path = ROOT,
) -> dict:
    """Transactionally archive an existing handoff Markdown file; remove source only after SHA-256 verification."""
    src_path = Path(src_path)
    if not src_path.is_file():
        raise FileNotFoundError(f"Handoff file not found: {src_path}")
    raw = src_path.read_bytes()
    src_sha = _sha256_bytes(raw)
    try:
        rel_src = src_path.resolve().relative_to(root.resolve()).as_posix()
    except ValueError:
        rel_src = src_path.name
    entry = _commit_archive_entry(
        raw,
        archive_dir=archive_dir,
        sidecar_obj=None,
        agent=agent,
        source=f"ingested:{rel_src}",
        note=note or f"Ingested from {rel_src}",
        force=force,
        root=root,
    )
    archived_path = archive_dir / entry["md_file"]
    if not archived_path.is_file() or _sha256_bytes(archived_path.read_bytes()) != src_sha:
        raise IOError(f"Post-archive verification failed for {archived_path}; source left untouched.")
    if remove_source:
        src_path.unlink()
        entry["source_removed"] = True
    else:
        entry["source_removed"] = False
    return entry


def find_root_handoffs(root: Path = ROOT) -> list[Path]:
    """Return any stray root-level handoff.md / HANDOFF.md files."""
    if not root.is_dir():
        return []
    found: list[Path] = []
    for p in sorted(root.iterdir()):
        if p.is_file() and p.name.lower() == "handoff.md":
            found.append(p)
    return found


def backup_root_handoff(
    *,
    root: Path = ROOT,
    archive_dir: Path = HANDOFF_ARCHIVE_DIR,
    agent: str = "external",
    note: str = "",
    remove_source: bool = True,
    force: bool = False,
) -> list[dict]:
    """Transactionally back up (and cleanly remove) any stray root `handoff.md` files."""
    backed_up: list[dict] = []
    for p in find_root_handoffs(root):
        backed_up.append(
            ingest_handoff_file(
                p,
                archive_dir=archive_dir,
                agent=agent,
                note=note or f"Transactional backup of root {p.name}",
                remove_source=remove_source,
                force=force,
                root=root,
            )
        )
    return backed_up


def generate_and_archive(
    *,
    root: Path = ROOT,
    archive_dir: Path = HANDOFF_ARCHIVE_DIR,
    agent: str = "antigravity",
    note: str = "",
    force: bool = False,
    backup_root_first: bool = True,
) -> dict:
    """Optionally back up any stray root handoff.md, then generate & archive a fresh snapshot."""
    backed = backup_root_handoff(root=root, archive_dir=archive_dir, remove_source=True) if backup_root_first else []
    state = collect_handoff_state()
    if note:
        state["note"] = note
    state["agent"] = agent
    md_text = render_markdown(state)
    entry = _commit_archive_entry(
        md_text.encode("utf-8"),
        archive_dir=archive_dir,
        sidecar_obj=state,
        agent=agent,
        source="generated",
        note=note,
        force=force,
        root=root,
    )
    return {"backed_up_root": backed, "archived": entry}


def list_archive(archive_dir: Path = HANDOFF_ARCHIVE_DIR) -> dict:
    index = _load_index(archive_dir)
    return {
        "archive_dir": str(archive_dir),
        "latest_version": index.get("latest_version", 0),
        "latest_md": index.get("latest_md"),
        "count": len(index.get("entries", [])),
        "entries": index.get("entries", []),
    }


def verify_archive(archive_dir: Path = HANDOFF_ARCHIVE_DIR) -> dict:
    """Cryptographically verify every archived handoff & sidecar in `index.json` against disk."""
    index = _load_index(archive_dir)
    entries = index.get("entries", [])
    errors: list[str] = []
    prev_ver = 0
    for e in entries:
        ver = int(e.get("version", -1))
        if ver != prev_ver + 1:
            errors.append(f"Non-monotonic version: expected {prev_ver + 1}, got {ver}")
        prev_ver = ver
        md_p = archive_dir / str(e.get("md_file", ""))
        if not md_p.is_file():
            errors.append(f"Missing archived file: {md_p.name}")
        else:
            actual = _sha256_bytes(md_p.read_bytes())
            if actual != e.get("sha256"):
                errors.append(f"SHA-256 mismatch on {md_p.name}: {actual} != {e.get('sha256')}")
        sc_name = e.get("sidecar_file")
        if sc_name:
            sc_p = archive_dir / str(sc_name)
            if not sc_p.is_file():
                errors.append(f"Missing sidecar file: {sc_p.name}")
            elif e.get("sidecar_sha256"):
                sc_actual = _sha256_bytes(sc_p.read_bytes())
                if sc_actual != e.get("sidecar_sha256"):
                    errors.append(f"Sidecar SHA-256 mismatch on {sc_p.name}")
    if entries:
        latest_md = archive_dir / "LATEST.md"
        if not latest_md.is_file():
            errors.append("Missing LATEST.md")
        elif _sha256_bytes(latest_md.read_bytes()) != entries[-1].get("sha256"):
            errors.append("LATEST.md SHA-256 does not match latest index entry")
    return {
        "ok": len(errors) == 0,
        "count": len(entries),
        "latest_version": index.get("latest_version", 0),
        "errors": errors,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--json", action="store_true", help="Print machine-readable JSON snapshot")
    ap.add_argument("--markdown", action="store_true", help="Print Markdown handoff snapshot (default)")
    ap.add_argument("--out", type=Path, default=None, help="Optional output file path")
    ap.add_argument("--archive", action="store_true",
                    help="Back up any stray root handoff.md, then generate & transactionally archive a new version")
    ap.add_argument("--backup-root", action="store_true",
                    help="Transactionally archive and remove any stray root handoff.md / HANDOFF.md")
    ap.add_argument("--ingest", type=Path, default=None,
                    help="Transactionally archive an existing handoff Markdown file into results/handoffs/")
    ap.add_argument("--remove-source", action="store_true",
                    help="With --ingest, delete source file after archived SHA-256 is verified")
    ap.add_argument("--list", action="store_true", help="List all versioned handoffs in results/handoffs/index.json")
    ap.add_argument("--verify-archive", action="store_true",
                    help="Verify SHA-256 integrity of every archived handoff in results/handoffs/")
    ap.add_argument("--archive-dir", type=Path, default=HANDOFF_ARCHIVE_DIR,
                    help="Override archive directory (default: results/handoffs)")
    ap.add_argument("--agent", type=str, default="antigravity", help="Agent/implementer label for archive metadata")
    ap.add_argument("--note", type=str, default="", help="Short note recorded in archive index.json")
    ap.add_argument("--force", action="store_true", help="Archive even if byte-identical to the latest version")
    args = ap.parse_args(argv)

    if args.backup_root:
        res = backup_root_handoff(
            archive_dir=args.archive_dir,
            agent=args.agent,
            note=args.note,
            remove_source=True,
            force=args.force,
        )
        print(json.dumps({"backed_up_root": res, "archive_dir": str(args.archive_dir)}, indent=2))
        return 0
    if args.ingest is not None:
        entry = ingest_handoff_file(
            args.ingest,
            archive_dir=args.archive_dir,
            agent=args.agent,
            note=args.note,
            remove_source=args.remove_source,
            force=args.force,
        )
        print(json.dumps(entry, indent=2))
        return 0
    if args.archive:
        res = generate_and_archive(
            archive_dir=args.archive_dir,
            agent=args.agent,
            note=args.note,
            force=args.force,
            backup_root_first=True,
        )
        print(json.dumps(res, indent=2))
        return 0
    if args.list:
        print(json.dumps(list_archive(args.archive_dir), indent=2))
        return 0
    if args.verify_archive:
        ver = verify_archive(args.archive_dir)
        print(json.dumps(ver, indent=2))
        return 0 if ver["ok"] else 1

    state = collect_handoff_state()
    text = json.dumps(state, indent=2) + "\n" if args.json else render_markdown(state)
    if args.out is not None:
        _atomic_write_bytes(args.out, text.encode("utf-8"))
    else:
        print(text, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
