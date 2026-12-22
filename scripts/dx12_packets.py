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


def packet_spans(events):
    """Parse one sequence's DxgKrnl packet into full DMA slice spans without double counting."""
    fields = defaultdict(list)
    for t, kind, flag in sorted(events):
        fields[kind].append((t, flag))
    if (len(fields[178]) != 1 or len(fields[180]) != 1 or fields[180][0][1]
            or not fields[175] or len(fields[175]) != len(fields[176])):
        return None
    queued, retired = fields[178][0][0], fields[180][0][0]
    prev = queued
    spans = []
    for i, ((begin, _), (end, preempted)) in enumerate(zip(fields[175], fields[176])):
        if not prev <= begin <= end <= retired or bool(preempted) != (i + 1 < len(fields[175])):
            return None
        spans.append((begin, end, bool(preempted)))
        prev = end
    return dict(
        queued=queued,
        dispatch=spans[0][0],
        stop=prev,
        preemptions=len(spans) - 1,
        spans=spans,
    )


def packet(events):
    # DMA Start can repeat when a preempted packet resumes. Keep first
    # dispatch, last completion and original queue time, never sum spans.
    info = packet_spans(events)
    if not info:
        return None
    return info["queued"], info["dispatch"], info["stop"], info["preemptions"]


def _merge_intervals(intervals):
    cleaned = sorted((float(a), float(b)) for a, b in intervals if b > a)
    if not cleaned:
        return []
    merged = [cleaned[0]]
    for a, b in cleaned[1:]:
        if a <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], b))
        else:
            merged.append((a, b))
    return merged


def union_duration(intervals):
    """Exact non-double-counted total duration across overlapping intervals."""
    return sum(b - a for a, b in _merge_intervals(intervals))


def intersection_duration(intervals_a, intervals_b):
    """Exact overlapping duration between two interval collections."""
    ma = _merge_intervals(intervals_a)
    mb = _merge_intervals(intervals_b)
    i = j = 0
    total = 0.0
    while i < len(ma) and j < len(mb):
        lo = max(ma[i][0], mb[j][0])
        hi = min(ma[i][1], mb[j][1])
        if hi > lo:
            total += hi - lo
        if ma[i][1] < mb[j][1]:
            i += 1
        else:
            j += 1
    return total


def classify_preemption(probe_interval, producer_packets, tol=0.25):
    """Distinguish confirmed mid-DMA preemption, concurrent execution, and ordinary queue ordering."""
    p_start, p_end = probe_interval
    if p_end < p_start:
        return dict(classification="inconclusive", interruption_ms=None)
    valid = [p for p in producer_packets if p and p.get("spans")]
    if not valid:
        return dict(classification="inconclusive", interruption_ms=None)

    for p in valid:
        spans = p["spans"]
        for idx in range(len(spans) - 1):
            b0, e0, pre0 = spans[idx]
            b1, _e1, _pre1 = spans[idx + 1]
            if pre0 and b0 <= p_start + tol and e0 <= p_end + tol and b1 >= p_start - tol and b1 >= e0:
                return dict(
                    classification="verified_preemption",
                    interruption_ms=max(0.0, round(e0 - p_start, 4)),
                )

    probe_span = [(p_start, p_end)]
    for p in valid:
        if intersection_duration(probe_span, [(b, e) for b, e, _ in p["spans"]]) > 0.01:
            return dict(classification="concurrent_engine", interruption_ms=None)

    for p in valid:
        if p["stop"] <= p_start + tol or p["dispatch"] >= p_end - tol:
            return dict(classification="ordinary_queue_order", interruption_ms=None)

    return dict(classification="inconclusive", interruption_ms=None)


def attribute_stalls(frames, rival_dma_spans=(), prior_hexen_spans=(), display_times_ms=()):
    """Non-double-counted stall buckets, >40ms post-HexEn markers, and separate >80ms delay vs gap counts."""
    rival_merged = _merge_intervals(rival_dma_spans)
    prior_merged = _merge_intervals(prior_hexen_spans)
    rows = []
    marker_over_40 = 0
    marker_over_40_rival_work = 0
    delay_over_80 = 0

    for idx, f in enumerate(frames):
        sub = float(f["submit_ms"])
        enq = f.get("enqueue_ms")
        dma0 = f.get("first_dma_ms")
        mk = f.get("marker_ms")
        rend = float(f["render_end_ms"])
        disp = float(f["display_ms"])
        anchor = float(f.get("notify_ms", sub))
        prior_end = float(f.get("prior_hexen_end_ms", sub))
        ind_mk = f.get("independent_marker_ms")

        intervals = []
        enq_to_dma = max(0.0, float(dma0) - float(enq)) if (enq is not None and dma0 is not None) else 0.0
        if enq is not None and dma0 is not None and float(dma0) > float(enq):
            intervals.append((float(enq), float(dma0)))
        dma_to_mk = max(0.0, float(mk) - float(dma0)) if (dma0 is not None and mk is not None) else 0.0
        if dma0 is not None and mk is not None and float(mk) > float(dma0):
            intervals.append((float(dma0), float(mk)))
        cmd_span = max(0.0, rend - float(mk)) if mk is not None else max(0.0, rend - sub)
        if rend > (float(mk) if mk is not None else sub):
            intervals.append((float(mk) if mk is not None else sub, rend))
        disp_wait = max(0.0, disp - rend)
        if disp > rend:
            intervals.append((rend, disp))

        win = [(sub, disp)]
        rival_ov = intersection_duration(win, rival_merged)
        prior_ov = intersection_duration(win, prior_merged)
        for lo, hi in rival_merged:
            ilo, ihi = max(sub, lo), min(disp, hi)
            if ihi > ilo:
                intervals.append((ilo, ihi))
        for lo, hi in prior_merged:
            ilo, ihi = max(sub, lo), min(disp, hi)
            if ihi > ilo:
                intervals.append((ilo, ihi))

        total = max(0.0, disp - sub)
        known_u = union_duration(intervals)
        unknown = max(0.0, total - known_u)
        e2e_delay = max(0.0, disp - anchor)
        if e2e_delay > 80.0:
            delay_over_80 += 1

        if ind_mk is not None:
            after_prior = float(ind_mk) - max(sub, prior_end)
            if after_prior > 40.0:
                marker_over_40 += 1
                if intersection_duration([(max(sub, prior_end), float(ind_mk))], rival_merged) > 0.1:
                    marker_over_40_rival_work += 1

        rows.append(dict(
            index=idx,
            frame_id=f.get("frame_id", idx),
            total_submit_to_display_ms=round(total, 4),
            notify_to_display_ms=round(e2e_delay, 4),
            enqueue_to_first_dma_ms=round(enq_to_dma, 4),
            dma_to_marker_ms=round(dma_to_mk, 4),
            cmdlist_span_ms=round(cmd_span, 4),
            rival_overlap_ms=round(rival_ov, 4),
            prior_hexen_overlap_ms=round(prior_ov, 4),
            display_wait_ms=round(disp_wait, 4),
            unknown_ms=round(unknown, 4),
        ))

    ordered_by_delay = sorted(rows, key=lambda r: r["notify_to_display_ms"])
    med_row = ordered_by_delay[len(ordered_by_delay) // 2] if ordered_by_delay else None
    p95_row = ordered_by_delay[max(0, (95 * len(ordered_by_delay) + 99) // 100 - 1)] if ordered_by_delay else None
    worst_10 = list(reversed(ordered_by_delay[-10:]))

    disp_seq = sorted(float(t) for t in display_times_ms)
    gaps = [b - a for a, b in zip(disp_seq, disp_seq[1:])]
    long_gap_over_80 = sum(1 for g in gaps if g > 80.0)

    return dict(
        frames=len(rows),
        independent_marker_over_40ms_after_prior=marker_over_40,
        independent_marker_over_40ms_with_rival_work=marker_over_40_rival_work,
        slow_display_delay_over_80ms=delay_over_80,
        long_display_gap_over_80ms=long_gap_over_80,
        timelines=dict(median=med_row, p95=p95_row, worst_10=worst_10),
    )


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


def render_packet(row, packets, submitted):
    """Single-list DIRECT only. Match both GPU timestamps, excluding overlapping packets."""
    submit, first, second, done, present = row[3], row[4], row[6], row[8], row[9]
    if second or len(row) != 12:
        return None
    scope = packets[bisect_left(submitted, submit):bisect_right(submitted, present)]
    matches = [p for p in scope if p[1]-.25 <= first <= done <= p[2]+.25]
    if len(matches) != 1:
        return None
    queued, dispatch, _, _ = matches[0]
    return dict(submit_to_queue=queued-submit, queue_to_dispatch=dispatch-queued,
                dispatch_to_first=first-dispatch, submit_to_first=first-submit,
                first_to_last=done-first)


def packet_metrics(samples, total):
    # Keep the 20 ms outlier report, but also expose the normal frame budget.
    if not samples or len(samples) < .95*total:
        return dict(matched=len(samples), qualified=False)
    return dict(matched=len(samples), qualified=True,
                **{k:dist(row[k] for row in samples) for k in samples[0]})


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
        slow, probes, renders = [], [], []
        total = delayed = matched = 0
        for row in session["hybrid"]["dx12_queue_ms"]:
            stages(row, True)
            start, marker = row[10:]
            if not lo <= start < hi:
                continue
            total += 1
            delayed += marker-start >= 20
            work = render_packet(row, ours, submitted)
            if work is not None:
                renders.append(work)
            # ExecuteCommandLists and Signal are both inside this CPU bracket.
            # Exclude ambiguous packets and clock disagreements.
            candidates = ours[bisect_left(submitted, start):bisect_right(submitted, row[0])]
            if len(candidates) != 1 or not candidates[0][1]-.25 <= marker <= candidates[0][2]+.25:
                continue
            matched += 1
            probes.append(dict(submit_to_marker=marker-start,
                               queue_to_dispatch=candidates[0][1]-candidates[0][0],
                               dispatch_to_marker=marker-candidates[0][1]))
            if marker-start >= 20:
                slow.append({k: classify(marker, candidates[0], queues[k]) for k in ("pulse","source")})
        if total < 20 or matched < .95*total:
            raise ValueError("Insufficient independent marker coverage")
        result[key] = summarize(slow,total,matched,delayed)
        result[key]["probe"] = packet_metrics(probes, total)
        result[key]["render"] = packet_metrics(renders, total)
        pooled.extend(slow)
    if not result or set(result) != expected:
        raise ValueError("Missing or unexpected fixture runs")
    counts = [sum(row[k] for row in result.values()) for k in ("total","matched","delayed")]
    return dict(pooled=summarize(pooled,*counts),runs=result)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    print(json.dumps(analyze(parser.parse_args().folder), indent=2))
