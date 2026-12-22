"""Join timed Hybrid corrections to Windows display events without estimating missing flips."""
import argparse
import json
import math
from collections import Counter, defaultdict
from pathlib import Path

from scripts.dx12_residence import dist
from scripts.renderer_report import capture_metrics, load


def selection_stats(rows, lo, hi, hz, shown):
    if not 0 < lo < hi or not 0 < hz < 1000:
        raise ValueError("Invalid session window or refresh rate")
    period = 1000 / hz
    stats = defaultdict(list)
    counts = Counter()
    buckets = Counter()
    caps = defaultdict(Counter)
    previous = last_edit = visible = None
    for row in rows:
        if len(row) not in (10, 12, 16) or (previous and len(previous) != len(row)):
            raise ValueError("Unknown or mixed effect clock layout")
        call, pick, seq, source, offer, start, end, published, taken, accepted = row[:10]
        cap, waited = row[10:12] if len(row) >= 12 else (None, 0)
        if len(row) == 16:
            cycle, target, requested, actual = row[12:]
            if min(row[12:]) < 0 or (target and not cycle) or (requested and not target):
                raise ValueError("Invalid phase trial")
        if waited < 0 or (cap is not None and cap < 0):
            raise ValueError("Negative cap or wait")
        if (not all(map(math.isfinite, row)) or not 0 < pick <= call or accepted not in (0, 1)
                or int(seq) != seq or seq < 0 or (previous and (pick <= previous[0] or seq < previous[2]))):
            raise ValueError("Invalid effect clock or sequence reset")
        changed = not previous or previous[2] != seq
        prior_pick = previous[1] if previous else None
        prior_call = previous[0] if previous else None
        previous = row
        if not seq or not lo <= call < hi:
            continue
        if not 0 < source <= offer <= start <= end <= published <= taken <= call:
            raise ValueError("Unordered inference timestamps")
        if changed and accepted and prior_pick is not None:
            if published < prior_pick:
                raise ValueError("New edit predates the preceding selection")
            counts["selected"] += 1
            if len(row) == 16:
                counts["clock_valid"] += cycle > 0
                if target:
                    counts["phase_targets"] += 1
                    counts["phase_late"] += published > target
                    stats["phase_margin"].append(target-published)
                    stats["phase_pick_error"].append(pick-target)
                    if requested:
                        counts["phase_waits"] += 1
                        stats["phase_wait"].append(actual)
                        stats["phase_overshoot"].append(actual-requested)
            counts["graph_return_before_prior_pick"] += end <= prior_pick
            counts["published_within_1ms_after_prior_pick"] += published - prior_pick <= 1
            counts["published_before_prior_present"] += published <= prior_call
            for key, value in dict(source_to_offer=offer-source, pending=start-offer,
                                   producer=published-start, return_to_publish=published-end,
                                   publish_to_take=taken-published, take_to_call=call-taken,
                                   age_at_call=call-source).items():
                stats[key].append(value)
            if last_edit is not None and seq == last_edit[2]+1:
                if cap is not None:
                    group = caps[str(cap)]
                    group["intervals"] += 1
                    group["waited"] += waited > 0
                    if pick-last_edit[1] > 2.5*period:
                        group["long"] += 1
                        group["long_with_cap_wait"] += waited > 0
                        stats["long_cap_wait"].append(waited)
                counts["consecutive"] += 1
                counts["producer_over_two_refreshes"] += published-start > 2*period
                if pick-last_edit[1] > 2.5*period:
                    counts["long_selection"] += 1
                    counts["long_idle_over_2ms"] += start-last_edit[7] > 2
                    counts["long_published_within_1ms"] += published-prior_pick <= 1
                    stats["long_idle"].append(start-last_edit[7])
                    stats["long_pending"].append(start-offer)
                stats["producer_idle"].append(start-last_edit[7])
                stats["publication_interval"].append(published-last_edit[7])
                stats["selection_interval"].append(pick-last_edit[1])
            last_edit = row
        flip = shown.get(call)
        if not accepted or flip is None or (visible and visible[0] == seq):
            continue
        if flip < call or (visible and flip < visible[1]):
            raise ValueError("Reordered display events")
        stats["age_at_first_display"].append(flip-source)
        stats["publish_to_first_display"].append(flip-published)
        stats["first_visible_call_to_display"].append(flip-call)
        if visible:
            gap = flip-visible[1]
            stats["visible_interval"].append(gap)
            buckets[str(round(gap/period))] += 1
        visible = seq, flip
    if not counts["selected"]:
        raise ValueError("No fresh selected corrections")
    return dict(counts=dict(counts), by_cap_hz=dict(caps), nearest_refresh_intervals=dict(buckets),
                ms={k:dist(v) for k,v in stats.items()})


def dxgi_intervals(info, window):
    """Count only adjacent confirmed IDs. Never bridge a hole or chain reset."""
    from scripts.presentation_audit import audit
    confirmed = {}
    audit(info, (), window, confirmed_out=confirmed)
    freq = info["qpc_frequency"]
    edits = info["hybrid"]["effect_clock_ms"]
    calls = [r for r in info["presentation_samples"] if r[3] == 0]
    if len(calls) != len(edits):
        raise ValueError("Incomplete effect to DXGI correspondence")
    gaps = Counter()
    prev = first = None
    for row, call in zip(edits, calls):
        if not 0 <= call[1] - round(row[0]*freq/1000) <= freq/1000:
            raise ValueError("DXGI call clock mismatch")
        key = confirmed.get(call[1])
        seq = row[2] if row[9] else 0
        if not key or not seq:
            first = prev = None
            continue
        epoch, frame, refresh = key
        if not prev or (epoch, frame) != (prev[0], prev[1]+1):
            first = None
        elif seq != prev[2]:
            if first and seq == prev[2]+1:
                gaps[refresh-first] += 1
            first = refresh
        prev = epoch, frame, seq
    return dict(confirmed_ids=len(confirmed), intervals=sum(gaps.values()),
                refresh_counts=dict(sorted(gaps.items())))


def report(path, hz, dxgi_only=False):
    info = load(path)
    h = info["hybrid"]
    rows = h["effect_clock_ms"]
    if [r[0] for r in rows] != [r[3] for r in h["capture_clock_ms"]]:
        raise ValueError("Different capture and effect sessions")
    events = path.with_suffix(".overlay.csv")
    shown = {}
    freq = info["qpc_frequency"]
    a,b = info["qpc_window"]
    lo,hi = a*1000/freq+1000, b*1000/freq-3000
    window = a+freq, b-3*freq
    if dxgi_only:
        return dict(preset=info["config"]["preset"],hz=hz,dxgi=dxgi_intervals(info, window),
                    **selection_stats(rows, lo, hi, hz, {}))
    timing = capture_metrics(info, events, shown_out=shown)
    if not shown or len(shown) != timing["displayed"]:
        raise ValueError("Missing or ambiguous display matches")
    audit = None
    if info.get("presentation_samples"):
        from scripts.presentation_audit import from_csv
        audit = from_csv(info, events, (a+freq,b-3*freq))
    return dict(preset=info["config"]["preset"], hz=hz, presentmon_displayed=len(shown),
                dxgi_audit=audit,
                matched=timing["matched"], calls=timing["calls"],
                **selection_stats(rows, lo, hi, hz, shown))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path)
    parser.add_argument("--hz", type=float, required=True, help="Measured fixed display refresh rate")
    parser.add_argument("--dxgi-only", action="store_true", help="Count adjacent DXGI refresh IDs independently of PresentMon")
    args = parser.parse_args()
    print(json.dumps(report(args.session, args.hz, args.dxgi_only), indent=2, allow_nan=False))
