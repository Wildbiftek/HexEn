"""Join synthetic DxgKrnl queue packets to independent, calibrated DX12 markers."""
import argparse
import csv
import json
from bisect import bisect_left, bisect_right
from collections import defaultdict
from pathlib import Path

from scripts.dx12_residence import dist, stages


def read_trace_extended(path):
    """Read DxgKrnl packet events (175/176/178/180) plus optional Context/Node (30/422) & Preemption (22)."""
    events = defaultdict(list)
    context_nodes = {}
    preemption_events = []
    with Path(path).open(encoding="ascii") as f:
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
                return hz, events, context_nodes, preemption_events
            if row[0] == "end":
                raise ValueError("Lost scheduler events")
            tick, pid, tid, kind, ctx, seq, flag = map(int, row)
            if kind in (178, 175, 176, 180):
                events[pid, ctx, seq].append((tick * 1000.0 / hz, kind, flag))
            elif kind in (30, 422) and ctx > 0 and flag != 0xFFFFFFFF:
                context_nodes[pid, ctx] = flag
            elif kind == 22:
                preemption_events.append((tick * 1000.0 / hz, pid, tid, kind, flag))
    raise ValueError("Missing trailer")


def read_trace(path):
    hz, events, _, _ = read_trace_extended(path)
    return hz, events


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


def _read_lpac_consumer_csv(consumer_csv: Path | None, hz: int) -> list[dict]:
    if not consumer_csv or not Path(consumer_csv).is_file() or hz <= 0:
        return []
    out = []
    with Path(consumer_csv).open(encoding="ascii") as f:
        for row in csv.DictReader(f):
            sub_qpc = int(float(row["submit_qpc"]))
            aft_qpc = int(float(row["submit_after_qpc"])) if row.get("submit_after_qpc") else sub_qpc
            wake_qpc = int(float(row["fence_wake_qpc"])) if row.get("fence_wake_qpc") else sub_qpc
            g0_qpc = float(row.get("gpu_start_qpc") or 0.0)
            g1_qpc = float(row.get("gpu_end_qpc") or 0.0)
            out.append({
                "seq": int(row.get("seq") or len(out) + 1),
                "submit_ms": sub_qpc * 1000.0 / hz,
                "submit_after_ms": aft_qpc * 1000.0 / hz,
                "gpu_start_ms": (g0_qpc * 1000.0 / hz) if g0_qpc > 0 else None,
                "gpu_end_ms": (g1_qpc * 1000.0 / hz) if g1_qpc > 0 else None,
                "wake_ms": wake_qpc * 1000.0 / hz,
                "gpu_exec_ms": float(row.get("gpu_exec_ms") or 0.0),
                "observed_service_delay_ms": float(row.get("observed_service_delay_ms") or 0.0),
                "cpu_fence_wait_ms": float(row.get("cpu_fence_wait_ms") or 0.0),
                "timed_out": int(row.get("timed_out") or 0) != 0,
            })
    return out


def correlate_lpac_pair(
    trace_path: Path | None,
    producer_csv: Path | None,
    consumer_csv: Path | None,
    producer_pid: int,
    consumer_pid: int,
    hz: int,
    *,
    trace_info: dict | None = None,
) -> dict:
    """Strictly join a two-process LPAC producer/consumer run against a DxgKrnl ETW CSV when present."""
    probes = _read_lpac_consumer_csv(consumer_csv, hz)
    valid_probes = [p for p in probes if not p["timed_out"]]
    if trace_path is None or not Path(trace_path).is_file():
        return {
            "trace_available": False,
            "attribution_status": "unresolved_no_etw",
            "trace_reason": (trace_info or {}).get("reason", "no_etw_trace"),
            "total_probes": len(valid_probes),
            "timeouts": len(probes) - len(valid_probes),
            "matched": 0,
            "ambiguous": 0,
            "unmatched": len(valid_probes),
            "coverage_pct": 0.0,
            "contexts_by_pid": {},
            "nodes_by_pid": {},
            "concurrent_dma_overlap_ms": 0.0,
            "classifications": {},
            "walkthrough": [],
        }

    trace_hz, events, context_nodes, preemption_events = read_trace_extended(Path(trace_path))
    if hz > 0 and trace_hz != hz:
        raise ValueError(f"QPC frequency mismatch between probe ({hz}) and ETW ({trace_hz})")

    pkts_by_pid = defaultdict(list)
    contexts_by_pid = defaultdict(set)
    nodes_by_pid = defaultdict(set)
    for (pid, ctx, seq), series in events.items():
        if pid not in (producer_pid, consumer_pid):
            continue
        info = packet_spans(series)
        if not info:
            continue
        node = context_nodes.get((pid, ctx))
        contexts_by_pid[pid].add(ctx)
        if node is not None:
            nodes_by_pid[pid].add(node)
        pkts_by_pid[pid].append({**info, "ctx": ctx, "seq": seq, "node": node})

    for pid in pkts_by_pid:
        pkts_by_pid[pid].sort(key=lambda p: p["queued"])

    prod_pkts = pkts_by_pid.get(producer_pid, [])
    cons_pkts = pkts_by_pid.get(consumer_pid, [])
    prod_spans = [(b, e) for p in prod_pkts for b, e, _ in p["spans"]]
    cons_spans = [(b, e) for p in cons_pkts for b, e, _ in p["spans"]]
    overlap_ms = round(intersection_duration(prod_spans, cons_spans), 4)

    matched = ambiguous = unmatched = 0
    sub_enq, enq_disp, disp_start, gexec, end_wake = [], [], [], [], []
    classes = defaultdict(int)
    walkthrough = []
    preempt_total = 0

    for pr in valid_probes:
        sub_ms = pr["submit_ms"]
        wake_ms = pr["wake_ms"]
        g0 = pr["gpu_start_ms"]
        g1 = pr["gpu_end_ms"]
        cands = []
        for pkt in cons_pkts:
            if not (sub_ms - 0.5 <= pkt["queued"] <= wake_ms + 0.5):
                continue
            if g0 is not None and g1 is not None:
                if pkt["dispatch"] - 0.5 <= g0 <= g1 <= pkt["stop"] + 0.5:
                    cands.append(pkt)
            elif pkt["stop"] <= wake_ms + 0.5:
                cands.append(pkt)
        if len(cands) == 0:
            unmatched += 1
            continue
        if len(cands) > 1:
            ambiguous += 1
            continue
        pkt = cands[0]
        matched += 1
        preempt_total += pkt["preemptions"]
        se = max(0.0, pkt["queued"] - sub_ms)
        ed = max(0.0, pkt["dispatch"] - pkt["queued"])
        ds = max(0.0, g0 - pkt["dispatch"]) if g0 is not None else None
        ge = pr["gpu_exec_ms"] if pr["gpu_exec_ms"] > 0 else max(0.0, pkt["stop"] - pkt["dispatch"])
        ew = max(0.0, wake_ms - (g1 if g1 is not None else pkt["stop"]))
        sub_enq.append(se)
        enq_disp.append(ed)
        if ds is not None:
            disp_start.append(ds)
        gexec.append(ge)
        end_wake.append(ew)
        cls = classify_preemption((pkt["dispatch"], pkt["stop"]), prod_pkts)
        cname = cls["classification"]
        classes[cname] += 1
        if len(walkthrough) < 12:
            prod_ov = round(intersection_duration([(pkt["dispatch"], pkt["stop"])], prod_spans), 4)
            walkthrough.append({
                "seq": pr["seq"],
                "pkt_seq": pkt["seq"],
                "ctx": pkt["ctx"],
                "node": pkt["node"] if pkt["node"] is not None else "unresolved",
                "submit_to_enqueue_ms": round(se, 4),
                "enqueue_to_dispatch_ms": round(ed, 4),
                "dispatch_to_gpu_start_ms": round(ds, 4) if ds is not None else None,
                "gpu_exec_ms": round(ge, 4),
                "gpu_end_to_wake_ms": round(ew, 4),
                "preemptions": pkt["preemptions"],
                "producer_overlap_ms": prod_ov,
                "classification": cname,
            })

    p_nodes = sorted(nodes_by_pid.get(producer_pid, set()))
    c_nodes = sorted(nodes_by_pid.get(consumer_pid, set()))
    if p_nodes and c_nodes and set(p_nodes).isdisjoint(c_nodes):
        attr = "distinct_wddm_nodes_observed"
    elif overlap_ms > 1.0:
        attr = "concurrent_dma_overlap_observed"
    elif not p_nodes or not c_nodes:
        attr = "packet_matched_nodes_unresolved"
    else:
        attr = "shared_node_serialized_or_interleaved"

    return {
        "trace_available": True,
        "attribution_status": attr,
        "hz": trace_hz,
        "total_probes": len(valid_probes),
        "timeouts": len(probes) - len(valid_probes),
        "matched": matched,
        "ambiguous": ambiguous,
        "unmatched": unmatched,
        "coverage_pct": round(100.0 * matched / max(1, len(valid_probes)), 2),
        "contexts_by_pid": {str(producer_pid): sorted(contexts_by_pid.get(producer_pid, set())),
                            str(consumer_pid): sorted(contexts_by_pid.get(consumer_pid, set()))},
        "nodes_by_pid": {str(producer_pid): p_nodes or ["unresolved"],
                         str(consumer_pid): c_nodes or ["unresolved"]},
        "producer_packets": len(prod_pkts),
        "consumer_packets": len(cons_pkts),
        "packet_preemptions": preempt_total,
        "attempt_preemption_events": sum(1 for _, p, _, _, _ in preemption_events if p in (producer_pid, consumer_pid)),
        "concurrent_dma_overlap_ms": overlap_ms,
        "classifications": dict(classes),
        "stages_ms": {
            "submit_to_enqueue": dist(sub_enq) if sub_enq else {"n": 0},
            "enqueue_to_dispatch": dist(enq_disp) if enq_disp else {"n": 0},
            "dispatch_to_gpu_start": dist(disp_start) if disp_start else {"n": 0},
            "gpu_exec": dist(gexec) if gexec else {"n": 0},
            "gpu_end_to_wake": dist(end_wake) if end_wake else {"n": 0},
        },
        "walkthrough": walkthrough,
    }


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    print(json.dumps(analyze(parser.parse_args().folder), indent=2))
