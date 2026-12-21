"""Join synthetic DxgKrnl queue packets to independent, calibrated DX12 markers."""
import argparse
import csv
import json
from bisect import bisect_left, bisect_right
from collections import defaultdict
from pathlib import Path

from scripts.dx12_residence import dist, stages


def read_trace(path):
    events = defaultdict(list)
    with path.open(encoding="ascii") as f:
        rows = csv.reader(f)
        header = next(rows, [])
        if len(header) != 4 or header[0] != "start" or header[2:] != ["50", "0"]:
            raise ValueError("Expected GPU-only fixture trace")
        hz = int(header[1])
        if hz <= 0:
            raise ValueError("Invalid QPC")
        for row in rows:
            if row == ["end", "0", "0", "0", "0", "0"]:
                if next(rows, None) is not None:
                    raise ValueError("Extra trace data")
                return hz, events
            if row[0] == "end":
                raise ValueError("Lost scheduler events")
            tick, pid, _, kind, ctx, seq, flag = map(int, row)
            if kind in (178, 175, 176, 180):
                events[pid, ctx, seq].append((tick*1000/hz, kind, flag))
    raise ValueError("Missing trailer")


def packet(events):
    # DMA Start can repeat when a preempted packet resumes. Keep first
    # dispatch, last completion and original queue time, never sum spans.
    fields = defaultdict(list)
    for t, kind, flag in sorted(events):
        fields[kind].append((t, flag))
    if (len(fields[178]) != 1 or len(fields[180]) != 1 or fields[180][0][1]
            or not fields[175] or len(fields[175]) != len(fields[176])):
        return None
    queued, retired = fields[178][0][0], fields[180][0][0]
    prev = queued
    for i, ((begin, _), (end, preempted)) in enumerate(zip(fields[175], fields[176])):
        if not prev <= begin <= end <= retired or bool(preempted) != (i+1 < len(fields[175])):
            return None
        prev = end
    return queued, fields[175][0][0], prev, len(fields[175])-1


def classify(marker, target, rivals):
    queued, dispatch, stop, preemptions = target
    if not dispatch-.25 <= marker <= stop+.25:
        raise ValueError("Marker outside DMA interval")
    return dict(queue_ms=dispatch-queued, dispatched_to_gpu_ms=marker-dispatch,
                preemptions=preemptions,
                older_live=any(q < queued < end for q, _, end, _ in rivals),
                newer_dispatched_first=any(q > queued and d < dispatch for q, d, _, _ in rivals),
                newer_completed_first=any(q > queued and end < marker for q, _, end, _ in rivals),
                older_ended_near=any(q < queued and end > queued and 0 <= marker-end <= 1
                                     for q, _, end, _ in rivals))


def summarize(slow, total, matched, delayed):
    summary = dict(total=total, matched=matched, delayed=delayed, delayed_matched=len(slow))
    for name in ("queue_ms","dispatched_to_gpu_ms","preemptions"):
        summary[name] = dist(s["pulse"][name] for s in slow)
    summary["dispatch_to_gpu_dominant"] = sum(
        s["pulse"]["dispatched_to_gpu_ms"] > s["pulse"]["queue_ms"] for s in slow)
    for role in ("pulse","source"):
        summary[role] = {name: sum(s[role][name] for s in slow) for name in
                         ("older_live","newer_dispatched_first","newer_completed_first","older_ended_near")}
    return summary


def analyze(root):
    hz, events = read_trace(root/"scheduler.csv")
    by_pid = defaultdict(list)
    for (pid, _, _), series in events.items():
        value = packet(series)
        if value:
            by_pid[pid].append(value)
    result, pooled = {}, []
    series = json.loads((root/"summary.json").read_text())
    expected = {f"{i}-{arm}" for arm in series["samples"] for i in range(series["rounds"])}
    for role_path in sorted(root.glob("*.roles.json")):
        key = role_path.name.removesuffix(".roles.json")
        roles = json.loads(role_path.read_text())
        session = json.loads((root/(key+".json")).read_text())
        pulse = json.loads((root/(key+".pulse.json")).read_text())
        if (set(roles) != {"source", "overlay", "pulse"} or len(set(roles.values())) != 3 or
                hz != pulse["frequency"] or hz != session["qpc_frequency"]):
            raise ValueError("Unpaired roles or clocks")
        lo, hi = (pulse[k]*1000/hz for k in ("start", "end"))
        if not session.get("direct_wgc") or session["dx12_failed"]:
            raise ValueError("Expected direct DX12")
        queues = {k: sorted(p for p in by_pid[v] if lo-100 <= p[0] <= hi+100) for k,v in roles.items()}
        if not all(queues.values()):
            raise ValueError("Fixture packets missing")
        ours = queues["overlay"]
        submitted = [p[0] for p in ours]
        slow = []
        total = delayed = matched = 0
        for row in session["hybrid"]["dx12_queue_ms"]:
            stages(row, True)
            start, marker = row[10:]
            if not lo <= start < hi:
                continue
            total += 1
            delayed += marker-start >= 20
            # ExecuteCommandLists and Signal are both inside this CPU bracket.
            # Exclude ambiguous packets and clock disagreements.
            candidates = ours[bisect_left(submitted, start):bisect_right(submitted, row[0])]
            if len(candidates) != 1 or not candidates[0][1]-.25 <= marker <= candidates[0][2]+.25:
                continue
            matched += 1
            if marker-start >= 20:
                slow.append({k: classify(marker, candidates[0], queues[k]) for k in ("pulse","source")})
        if total < 20 or matched < .95*total:
            raise ValueError("Insufficient independent marker coverage")
        result[key] = summarize(slow,total,matched,delayed)
        pooled.extend(slow)
    if not result or set(result) != expected:
        raise ValueError("Missing or unexpected fixture runs")
    counts = [sum(row[k] for row in result.values()) for k in ("total","matched","delayed")]
    return dict(pooled=summarize(pooled,*counts),runs=result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    print(json.dumps(analyze(parser.parse_args().folder), indent=2))
