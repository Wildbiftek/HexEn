"""Read-only Phase 1 audits (1a, 3a, 4a):
  - 1a: dx12_failed, recovery_events, and consecutive timeouts in admission_slow across saved session JSONs.
  - 3a: "Worker error" / "QNN=" hits in saved results logs/JSONs + read-only Windows Event Log query for NPU restarts.
  - 4a: Warm and Hot transition trigger breakdown (watts vs latency creep vs both) across saved governor_clock rows.
"""
from __future__ import annotations

import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import subprocess
import time
from typing import Any


ROOT = Path(__file__).resolve().parent.parent
RESULTS_DIR = ROOT / "results"

QNN_ERR_RE = re.compile(r"(Worker error:|QNN=\d+)")


def classify_timeout_streaks(events: list[list[Any]], timeout_idx: int = 4) -> dict[str, Any]:
    """Identify consecutive timeout runs inside admission_slow.events."""
    streaks: list[dict[str, Any]] = []
    cur_start = -1
    cur_len = 0
    total_timeouts = 0
    for idx, row in enumerate(events):
        is_to = bool(row[timeout_idx]) if isinstance(row, (list, tuple)) and len(row) > timeout_idx else False
        if is_to:
            total_timeouts += 1
            if cur_start < 0:
                cur_start = idx
                cur_len = 1
            else:
                cur_len += 1
        else:
            if cur_len > 0:
                streaks.append({
                    "start_row": cur_start,
                    "end_row": idx - 1,
                    "length": cur_len,
                    "start_s": events[cur_start][0] if events[cur_start] else None,
                    "end_s": events[idx - 1][0] if events[idx - 1] else None,
                })
                cur_start = -1
                cur_len = 0
    if cur_len > 0:
        streaks.append({
            "start_row": cur_start,
            "end_row": len(events) - 1,
            "length": cur_len,
            "start_s": events[cur_start][0] if events[cur_start] else None,
            "end_s": events[-1][0] if events[-1] else None,
        })
    return {
        "total_events": len(events),
        "total_timeouts": total_timeouts,
        "streaks": streaks,
        "max_streak": max((s["length"] for s in streaks), default=0),
        "streaks_ge_3": [s for s in streaks if s["length"] >= 3],
    }


def _extract_game_label(data: dict[str, Any], path: Path) -> str:
    cap = data.get("capture") if isinstance(data.get("capture"), dict) else {}
    for k in ("app_exe", "process_name", "target_exe", "exe", "window_title"):
        v = cap.get(k) or data.get(k)
        if isinstance(v, str) and v.strip():
            return v.strip()
    return f"{path.parent.name}/{path.name}"


def _preceding_context(data: dict[str, Any]) -> dict[str, Any]:
    cap = data.get("capture") if isinstance(data.get("capture"), dict) else {}
    cfg = data.get("config") if isinstance(data.get("config"), dict) else {}
    return {
        "presentation": data.get("presentation"),
        "hybrid_requested": data.get("hybrid_requested"),
        "dx12_failed": data.get("dx12_failed"),
        "capture_error": cap.get("error") or cap.get("last_error") or data.get("last_attach_error"),
        "capture_status": cap.get("status"),
        "capture_mode": cap.get("mode"),
        "hdr_active": cfg.get("hdr_active"),
        "preset": cfg.get("preset"),
        "worker_error": data.get("worker_error") or None,
        "opaque_fallbacks": data.get("opaque_fallbacks"),
    }


def _cap_to_state(cap_hz: float) -> str:
    if cap_hz <= 0.1:
        return "Cool"
    if cap_hz <= 46.0:
        return "Hot"
    return "Warm"


def classify_governor_row_cause(row: list[Any], target_state: str, prev_row: list[Any] | None = None) -> str:
    """Classify why ThermalPacingGovernor entered Warm or Hot at a governor_clock row."""
    # Columns: [tp1, log_frames, avg_qnn, cold_qnn_ms, ema_qnn_ms, watts, ac_now, hot_streak, cap_npu_hz, qnn_ms, baseline_samples]
    def _signals(r: list[Any]) -> tuple[bool, bool, bool, bool, bool]:
        cold = float(r[3])
        ema = float(r[4])
        watts = float(r[5])
        ac = int(round(float(r[6])))
        bsamp = int(round(float(r[10]))) if len(r) > 10 else 0
        creep = (ema / cold) if (cold > 1.0 and bsamp >= 12) else 1.0
        on_bat = (ac == 0)
        has_w = (watts > 0.5)
        w_hot = has_w and (watts >= (28.0 if on_bat else 48.0))
        c_hot = creep >= 1.18
        w_warm = on_bat or (has_w and watts >= 37.0)
        c_warm = creep >= 1.10
        return w_hot, c_hot, w_warm, c_warm, on_bat

    w_hot, c_hot, w_warm, c_warm, on_bat = _signals(row)
    if prev_row is not None and target_state == "Hot":
        pw_hot, pc_hot, _, _, _ = _signals(prev_row)
        w_hot = w_hot or pw_hot
        c_hot = c_hot or pc_hot
    if target_state == "Hot":
        if w_hot and c_hot:
            return "both"
        if w_hot:
            return "watts_only"
        if c_hot:
            return "latency_creep_only"
        return "unknown"
    if target_state == "Warm":
        if on_bat and not c_warm and not (float(row[5]) >= 37.0):
            return "battery_only"
        if w_warm and c_warm:
            return "both"
        if w_warm:
            return "watts_only"
        if c_warm:
            return "latency_creep_only"
        return "unknown"
    return "cool_or_other"


def analyze_governor_clock_rows(rows: list[list[Any]]) -> dict[str, Any]:
    prev_state = "Cool"
    prev_row = None
    transitions: list[dict[str, Any]] = []
    counts: Counter[str] = Counter()
    max_creep = 1.0
    max_watts = 0.0
    for idx, row in enumerate(rows):
        if not isinstance(row, list) or len(row) < 9:
            continue
        cap_hz = float(row[8])
        state = _cap_to_state(cap_hz)
        cold = float(row[3])
        ema = float(row[4])
        watts = float(row[5])
        bsamp = int(round(float(row[10]))) if len(row) > 10 else 0
        creep = (ema / cold) if (cold > 1.0 and bsamp >= 12) else 1.0
        max_creep = max(max_creep, creep)
        if watts > 0:
            max_watts = max(max_watts, watts)
        if state != prev_state:
            if (prev_state == "Cool" and state == "Warm") or (state == "Hot" and prev_state in ("Cool", "Warm")):
                cause = classify_governor_row_cause(row, state, prev_row)
                counts[f"{state}:{cause}"] += 1
                transitions.append({
                    "row_idx": idx,
                    "from": prev_state,
                    "to": state,
                    "cause": cause,
                    "tp_ms": round(float(row[0]), 1),
                    "watts": round(watts, 2),
                    "ac": int(round(float(row[6]))),
                    "cold_qnn_ms": round(cold, 3),
                    "ema_qnn_ms": round(ema, 3),
                    "creep": round(creep, 4),
                    "baseline_samples": bsamp,
                })
            elif prev_state == "Hot" and state == "Warm":
                counts["Cooldown:Hot->Warm"] += 1
            elif state == "Cool":
                counts[f"Cooldown:{prev_state}->Cool"] += 1
        prev_state = state
        prev_row = row
    return {
        "rows": len(rows),
        "max_creep": round(max_creep, 4),
        "max_watts": round(max_watts, 2),
        "transitions": transitions,
        "transition_counts": dict(counts),
    }


def scan_results(results_dir: Path, max_bytes: int = 50 * 1024 * 1024) -> dict[str, Any]:
    results_dir = results_dir.resolve()
    needles = (b"dx12_failed", b"recovery_events", b"admission_slow", b"governor_clock", b"Worker error", b"QNN=")

    json_scanned = 0
    json_parsed = 0
    dx12_failed_cases: list[dict[str, Any]] = []
    recovery_event_cases: list[dict[str, Any]] = []
    timeout_cases: list[dict[str, Any]] = []
    timeout_streak_ge3_cases: list[dict[str, Any]] = []
    gov_sessions = 0
    gov_transition_totals: Counter[str] = Counter()
    gov_samples: list[dict[str, Any]] = []
    npu_text_hits: list[dict[str, Any]] = []
    text_scanned = 0

    for cur_str, dirs, files in os.walk(results_dir):
        cur = Path(cur_str)
        # Skip huge model context artifacts if any live under results
        dirs[:] = [d for d in dirs if d != "context"]
        for fname in files:
            fpath = cur / fname
            low = fname.lower()
            try:
                sz = fpath.stat().st_size
            except OSError:
                continue
            if sz < 10 or sz > max_bytes:
                continue

            if low.endswith((".log", ".txt")):
                text_scanned += 1
                try:
                    raw = fpath.read_bytes()
                except OSError:
                    continue
                if b"Worker error" in raw or b"QNN=" in raw:
                    text = raw.decode("utf-8", errors="replace")
                    for lineno, line in enumerate(text.splitlines(), 1):
                        if QNN_ERR_RE.search(line):
                            npu_text_hits.append({
                                "file": str(fpath.relative_to(results_dir).as_posix()),
                                "line": lineno,
                                "text": line.strip()[:300],
                            })
                continue

            if not low.endswith(".json"):
                continue
            json_scanned += 1
            if low.endswith((".energy.json", ".display.json")) or low in ("power.json", "dispatch.json", "observations.json"):
                continue
            try:
                raw = fpath.read_bytes()
            except OSError:
                continue
            if not any(n in raw for n in needles):
                continue

            # Check raw text hits for Worker error / QNN=
            if b"Worker error" in raw or b"QNN=" in raw:
                text = raw.decode("utf-8", errors="replace")
                for lineno, line in enumerate(text.splitlines(), 1):
                    if QNN_ERR_RE.search(line):
                        npu_text_hits.append({
                            "file": str(fpath.relative_to(results_dir).as_posix()),
                            "line": lineno,
                            "text": line.strip()[:300],
                        })

            try:
                data = json.loads(raw.decode("utf-8", errors="replace"))
            except json.JSONDecodeError:
                continue
            if not isinstance(data, dict):
                continue
            json_parsed += 1
            rel = fpath.relative_to(results_dir).as_posix()
            game = _extract_game_label(data, fpath)
            ctx = _preceding_context(data)

            # 1a: dx12_failed
            if data.get("dx12_failed") is True:
                dx12_failed_cases.append({"file": rel, "game": game, "context": ctx})

            # 1a: recovery_events
            counters = data.get("counters") if isinstance(data.get("counters"), dict) else {}
            rec_cnt = data.get("recovery_events")
            if rec_cnt is None:
                rec_cnt = counters.get("recovery_events", 0)
            if isinstance(rec_cnt, (int, float)) and rec_cnt > 0:
                recovery_event_cases.append({
                    "file": rel,
                    "game": game,
                    "recovery_events": int(rec_cnt),
                    "context": ctx,
                })

            # 1a: admission_slow consecutive timeouts
            adm_slow = data.get("admission_slow") if isinstance(data.get("admission_slow"), dict) else None
            if adm_slow and isinstance(adm_slow.get("events"), list):
                st = classify_timeout_streaks(adm_slow["events"])
                if st["total_timeouts"] > 0:
                    entry = {
                        "file": rel,
                        "game": game,
                        "total_events": st["total_events"],
                        "total_timeouts": st["total_timeouts"],
                        "max_streak": st["max_streak"],
                        "streaks_ge_3_count": len(st["streaks_ge_3"]),
                        "streaks_ge_3": st["streaks_ge_3"][:10],
                        "first_timeout_context": adm_slow["events"][st["streaks"][0]["start_row"]] if st["streaks"] else None,
                        "context": ctx,
                    }
                    timeout_cases.append(entry)
                    if st["streaks_ge_3"]:
                        timeout_streak_ge3_cases.append(entry)

            # 4a: governor_clock
            hybrid = data.get("hybrid") if isinstance(data.get("hybrid"), dict) else {}
            gc = hybrid.get("governor_clock")
            if isinstance(gc, list) and gc:
                gov_sessions += 1
                gres = analyze_governor_clock_rows(gc)
                for k, v in gres["transition_counts"].items():
                    gov_transition_totals[k] += v
                if gres["transitions"]:
                    gov_samples.append({
                        "file": rel,
                        "game": game,
                        **gres,
                    })

    return {
        "scan_counts": {
            "json_files_seen": json_scanned,
            "json_files_parsed": json_parsed,
            "log_txt_files_scanned": text_scanned,
        },
        "audit_1a": {
            "dx12_failed_count": len(dx12_failed_cases),
            "dx12_failed_cases": dx12_failed_cases,
            "recovery_event_sessions": len(recovery_event_cases),
            "recovery_events_total": sum(x["recovery_events"] for x in recovery_event_cases),
            "recovery_event_cases": recovery_event_cases,
            "admission_slow_timeout_sessions": len(timeout_cases),
            "admission_slow_streak_ge3_sessions": len(timeout_streak_ge3_cases),
            "admission_slow_streak_ge3_cases": timeout_streak_ge3_cases,
            "admission_slow_timeout_cases_sample": timeout_cases[:25],
        },
        "audit_3a_logs": {
            "total_hits": len(npu_text_hits),
            "worker_error_hits": sum(1 for h in npu_text_hits if "Worker error:" in h["text"]),
            "qnn_error_hits": sum(1 for h in npu_text_hits if "QNN=" in h["text"]),
            "hits": npu_text_hits[:50],
        },
        "audit_4a": {
            "sessions_with_governor_clock": gov_sessions,
            "sessions_with_transitions": len(gov_samples),
            "transition_totals": dict(gov_transition_totals),
            "sessions": gov_samples,
        },
    }


def query_windows_npu_events(days: int = 90) -> dict[str, Any]:
    import base64

    ps = (
        "$ErrorActionPreference='SilentlyContinue'; "
        f"$cutoff=(Get-Date).AddDays(-{int(days)}); "
        "$prov = Get-WinEvent -ListProvider * | Where-Object { "
        "$_.Name -match 'Qualcomm|Hexagon|QNN|HTP|NPU|FastRPC|qchvx|qcnsp|adsp|Compute' } | "
        "Select-Object -ExpandProperty Name; "
        "$rows = @(); $errs = @(); "
        "$cdsp_starts = @(); $cdsp_non_idle = @(); $boots = @(); "
        "try { "
        "  $qall = Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='Qualcomm-Combined-Subsystem-Driver'; StartTime=$cutoff} -ErrorAction Stop; "
        "  foreach ($e in $qall) { "
        "    if ($e.Message -match 'CDSP subsystem started') { $cdsp_starts += $e.TimeCreated.ToString('o') } "
        "    if ($e.Level -le 3 -or $e.Message -notmatch 'Idle State|subsystem started') { "
        "      $cdsp_non_idle += [PSCustomObject]@{time=$e.TimeCreated.ToString('o'); id=$e.Id; level=$e.LevelDisplayName; msg=$e.Message} "
        "    } "
        "  } "
        "} catch { $errs += \"qcsd : $($_.Exception.Message)\" }; "
        "try { "
        "  $be = Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='Microsoft-Windows-Kernel-General'; Id=12; StartTime=$cutoff} -ErrorAction Stop; "
        "  foreach ($b in $be) { $boots += $b.TimeCreated.ToString('o') } "
        "} catch {}; "
        "foreach ($ln in @('System','Application')) { "
        "  try { "
        "    $ev = Get-WinEvent -FilterHashtable @{LogName=$ln; StartTime=$cutoff} -ErrorAction Stop | Where-Object { "
        "      $_.ProviderName -match 'Qualcomm|Hexagon|QNN|HTP|NPU|FastRPC|qchvx|qcnsp|adsp' -or "
        "      $_.Message -match 'Qualcomm.*NPU|Hexagon|FastRPC|qcadsprpc|qchvx|qcnsp|QnnHtp' "
        "    }; "
        "    foreach ($e in ($ev | Select-Object -First 40)) { "
        "      $rows += [PSCustomObject]@{log=$ln; time=$e.TimeCreated.ToString('o'); provider=$e.ProviderName; id=$e.Id; level=$e.LevelDisplayName; msg=($e.Message -replace '\\s+',' ').Substring(0,[Math]::Min(240,$e.Message.Length))} "
        "    } "
        "  } catch { $errs += \"$ln : $($_.Exception.Message)\" } "
        "}; "
        "@{providers=@($prov); events=@($rows); cdsp_starts=@($cdsp_starts); cdsp_non_idle_or_warn=@($cdsp_non_idle); kernel_boots=@($boots); query_errors=@($errs)} | ConvertTo-Json -Depth 4"
    )
    enc = base64.b64encode(ps.encode("utf-16-le")).decode("ascii")
    proc = subprocess.run(
        ["powershell", "-NoProfile", "-EncodedCommand", enc],
        capture_output=True, text=True, timeout=60, check=False,
    )
    if proc.returncode != 0 or not proc.stdout.strip():
        return {"returncode": proc.returncode, "stderr": proc.stderr.strip()[:400], "providers": [], "events": []}
    try:
        return json.loads(proc.stdout)
    except json.JSONDecodeError:
        return {"returncode": proc.returncode, "raw": proc.stdout[:400], "providers": [], "events": []}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--results-dir", type=Path, default=RESULTS_DIR)
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument("--skip-eventlog", action="store_true")
    args = ap.parse_args()

    t0 = time.monotonic()
    rep = scan_results(args.results_dir)
    if not args.skip_eventlog:
        rep["audit_3a_eventlog"] = query_windows_npu_events(days=90)
    rep["elapsed_s"] = round(time.monotonic() - t0, 2)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(rep, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({
        "elapsed_s": rep["elapsed_s"],
        "scan_counts": rep["scan_counts"],
        "audit_1a_summary": {k: v for k, v in rep["audit_1a"].items() if not isinstance(v, list)},
        "audit_3a_logs_summary": {k: v for k, v in rep["audit_3a_logs"].items() if not isinstance(v, list)},
        "audit_3a_eventlog_events": len((rep.get("audit_3a_eventlog") or {}).get("events") or []),
        "audit_4a_summary": {k: v for k, v in rep["audit_4a"].items() if not isinstance(v, list)},
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
