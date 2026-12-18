"""Measure the first newer correction after a randomized emergency redraw deadline."""
import argparse
import json
import math
from pathlib import Path
import statistics

from scripts.presentation_modes import MODES, verify

COLUMNS = ["draw", "gap", "pending", "redraw", "map", "present", "correction", "age"]


def distribution(values):
    if not values:
        return {"n": 0}
    return dict(n=len(values), median=round(statistics.median(values), 3),
                mean=round(statistics.mean(values), 3),
                p95=round(sorted(values)[math.ceil(.95 * len(values)) - 1], 3))


def summarize(sessions):
    # Keep failed submissions in the assigned group. Never form a pair across runs.
    groups = {True: [], False: []}
    pairs = []
    for session in sessions:
        stages = session["live_stages_ms"]
        study = stages.get("redraw_study", {})
        if study and study.get("columns") != COLUMNS:
            raise ValueError("Unknown redraw columns")
        rows = []
        for event in study.get("events", []):
            if (len(event) != len(COLUMNS) or type(event[0]) is not bool or
                    any(not math.isfinite(x) or (x < 0 and x != -1) for x in event[1:])):
                raise ValueError("Invalid redraw event")
            row = dict(zip(COLUMNS, event))
            if (not row["draw"] and row["redraw"] >= 0 or
                    (row["correction"] >= 0) != (row["age"] >= 0) or
                    row["correction"] >= 0 and not 0 <= row["map"] <= row["present"] <= row["correction"]):
                raise ValueError("Inconsistent correction timing")
            rows.append(row)
            groups[row["draw"]].append(row)
        if sum(r["redraw"] >= 0 for r in rows) != stages["ring"]["late_redraws"]:
            raise ValueError("Redraw accounting mismatch")
        for a, b in zip(rows[::2], rows[1::2]):
            if a["draw"] == b["draw"]:
                raise ValueError("Unbalanced assignment")
            pairs.append((a, b) if a["draw"] else (b, a))
    result = {}
    for draw, events in groups.items():
        result["draw" if draw else "skip"] = dict(
            assigned=len(events), missing=sum(r["correction"] < 0 for r in events),
            **{k: distribution([r[k] for r in events if r[k] >= 0]) for k in COLUMNS[1:]})
    result["pairs"] = len(pairs)
    result["correction_later"] = sum(a["correction"] > b["correction"] >= 0 for a, b in pairs)
    result["correction_earlier"] = sum(b["correction"] > a["correction"] >= 0 for a, b in pairs)
    result["draw_minus_skip_ms"] = {
        k: distribution([a[k] - b[k] for a, b in pairs if min(a[k], b[k]) >= 0])
        for k in ("gap", "pending", "map", "present", "correction", "age")}
    return result


def compare(sessions):
    signature = None
    windows = set()
    for session in sessions:
        verify(session, *MODES["probe32"], "probe32")
        config, capture = session["config"], session["capture"]
        if (not config["enabled"] or config["sync_mode"] or not config["local_motion"] or
                capture["retries"] or session["counters"]["npu_calls"] < 5):
            raise ValueError("Interrupted or inactive Async capture")
        current = (session["resolution"], capture["actual"], config["preset"], config["boost"],
                   config["native_mode"], config["hdr_active"], session["effective_share_cpu"])
        if signature is not None and signature != current:
            raise ValueError("Player settings changed")
        signature = current
        window = tuple(session["qpc_window"])
        if window in windows:
            raise ValueError("Duplicate session")
        windows.add(window)
    result = summarize(sessions)
    if not result["draw_minus_skip_ms"]["correction"]["n"]:
        raise ValueError("No complete pairs with a newer correction")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sessions", type=Path, nargs="+")
    args = parser.parse_args()
    data = [json.loads(path.read_bytes()) for path in args.sessions]
    print(json.dumps(compare(data), indent=2))
