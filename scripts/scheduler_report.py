"""Join Windows CSwitch/ReadyThread events with HexEn readback samples by PID, TID and QPC."""
import argparse
from bisect import bisect_left
from collections import defaultdict
import csv
import json
import math
from pathlib import Path
import statistics

from scripts.readback_trace import samples


def read_events(source):
    by_thread = defaultdict(list)
    gpu = []
    with source.open(encoding="ascii", newline="") as stream:
        rows = csv.reader(stream)
        first = next(rows, [])
        if len(first) != 4 or first[0] != "start" or first[2] != "0" or int(first[1]) <= 0:
            raise ValueError("CPU scheduler unavailable")
        freq = int(first[1])
        for row in rows:
            if row[0] == "end":
                if len(row) != 6 or any(map(int, row[1:])) or next(rows, None) is not None:
                    raise ValueError("Lost scheduler events")
                break
            tick, pid, tid, kind, context, sequence, state = map(int, row)
            if kind in (36, 37, 50):
                by_thread[pid, tid].append((tick * 1000 / freq, kind, state))
            elif 175 <= kind <= 180:
                gpu.append((tick, pid, tid, kind, context, sequence, state))
        else:
            raise ValueError("Missing scheduler trailer")
    for events in by_thread.values():
        events.sort(key=lambda e: e[0])
    return freq, by_thread, packet_index(gpu, freq) if first[3] == "0" else {}


def packet_index(rows, freq):
    """Retain submissions by the display thread, with matching DMA timestamps."""
    packets = defaultdict(dict)
    for tick, pid, tid, kind, context, sequence, detail in rows:
        if kind not in (178, 175, 176, 180):
            continue
        packet = packets[pid, context, sequence]
        if kind in packet or (kind == 180 and detail):
            packet["invalid"] = True
        packet[kind] = tick * 1000 / freq
        if kind == 178:
            packet["tid"] = tid
    by_thread = defaultdict(list)
    for (pid, _, _), packet in packets.items():
        if 178 not in packet:
            continue
        start = packet[178]
        dispatch = packet.get(175, -1)
        stop = packet.get(176, -1)
        finish = packet.get(180, -1)
        valid = not packet.get("invalid") and start <= dispatch <= stop <= finish
        by_thread[pid, packet["tid"]].append((start, dispatch, stop, finish, valid))
    for events in by_thread.values():
        events.sort()
    return by_thread


def gpu_interval(events, start, submit_end, completion):
    """Last display packet issued during probe/copy submission, without summing overlaps."""
    i = bisect_left(events, (submit_end,)) - 1
    if i < 0:
        return None
    issued, dispatch, stop, finish, valid = events[i]
    if not valid or issued < start or finish > completion:
        return None
    return {"queue_to_dma": dispatch-issued, "dma_span": stop-dispatch,
            "retire": finish-stop, "after_retire": completion-finish}



def account(events, start, end):
    # Both endpoints are clock reads on the running display thread. Partition
    # each switch-out through switch-in interval, preserving ambiguous gaps.
    costs = dict(blocked=0., wake=0., preempted=0., unknown=0.)
    out = ready = None
    state = None
    for i in range(bisect_left(events, (start,)), len(events)):
        t, kind, value = events[i]
        if t >= end:
            break
        if kind == 37:
            if out is not None:
                raise ValueError("Unpaired switch out")
            out, state = t, value
        elif kind == 50:
            # A ready event can race with blocking, including while on CPU.
            if out is not None and ready is None:
                ready = t
        elif kind == 36:
            if out is None:
                raise ValueError("Unpaired switch in")
            if state in (1, 3):  # Ready or Standby
                costs["preempted"] += t - out
            elif state == 5 and ready is not None:  # Waiting
                costs["blocked"] += ready - out
                costs["wake"] += t - ready
            else:
                costs["unknown"] += t - out
            out = ready = None
    if out is not None:
        raise ValueError("Missing switch in")
    costs["scheduled"] = end - start - sum(costs.values())
    costs["total"] = end - start
    return costs


def measure(session, freq, by_thread, packets):
    trace = session["live_stages_ms"]["queue_trace"]
    if session["qpc_frequency"] != freq or not trace.get("pid"):
        raise ValueError("Missing or inconsistent clock or PID")
    cols = trace["columns"]
    if not {"start_ms", "thread_id"}.issubset(cols):
        raise ValueError("Rebuild the player to record the clock and thread ID")
    # Reuse the queue analyzer's validity and fallback checks.
    valid = list(samples(session))
    raw = [dict(zip(cols, row, strict=True)) for row in trace["rows"]]
    rows = []
    for item, timing in zip((r for r in raw if r["before_acquire"] != -1), valid, strict=True):
        start = item["start_ms"]
        end = start + timing["total"]
        events = by_thread.get((trace["pid"], item["thread_id"]))
        if not events or not events[0][0] <= start < end <= events[-1][0]:
            raise ValueError("Scheduler trace does not cover this display thread")
        costs = account(events, start, end)
        # Only count sleeps inside the observed event-wait portion, excluding
        # submission, Map and capture setup. The GPU intervals overlap these waits.
        begin = start + timing["submit"]
        finish = start + item["full"]
        waiting = account(events, begin, finish)
        costs["event_blocked"] = waiting["blocked"]
        thread = trace["pid"], item["thread_id"]
        costs["packet"] = gpu_interval(packets.get(thread, []), start, begin, finish)
        rows.append(costs)
    return rows


def distribution(rows):
    result = {"n": len(rows)}
    if rows:
        for name in rows[0]:
            if name == "packet":
                continue
            values = sorted(r[name] for r in rows)
            result[name] = {"mean": statistics.mean(values), "p95": values[math.ceil(len(values)*.95)-1]}
    return result


def report(rows, slow_ms=45.):
    if not rows or not math.isfinite(slow_ms) or slow_ms <= 0:
        raise ValueError("Need samples and a positive threshold")
    result = {}
    for key, group in (("all", rows), ("slow", [r for r in rows if r["total"] >= slow_ms])):
        result[key] = distribution(group)
        if group and "packet" in group[0]:
            joined = [dict(r["packet"], total=r["total"], wake=r["wake"]) for r in group if r["packet"]]
            result[key]["matched_gpu"] = distribution(joined)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("events", type=Path)
    parser.add_argument("logs", nargs="+", type=Path)
    parser.add_argument("--slow-ms", type=float, default=45.)
    args = parser.parse_args()
    clock, threads, packets = read_events(args.events)
    timing = [row for path in args.logs for row in measure(json.loads(path.read_bytes()), clock, threads, packets)]
    print(json.dumps(report(timing, args.slow_ms), indent=2))
