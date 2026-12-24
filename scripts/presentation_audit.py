"""Cross-check only identifiable overlay presents. Never fill holes in either trace."""
import bisect
import csv
import json
from collections import Counter
from pathlib import Path


def audit(session, rows, window, pid=None, *, confirmed_out=None, flagged_out=None):
    """Join on QPC inside Present1. Epochs fence chain replacement and resize."""
    lo, hi = window
    hz = session["qpc_frequency"]
    if not 0 < lo < hi or hz <= 0:
        raise ValueError("Bad comparison window")
    calls, shown, failures = [], {}, Counter()
    identities = set()

    def observe(epoch, status, frame, refresh):
        if status:
            failures[str(status)] += 1
        elif frame and refresh:
            key = epoch, frame
            if shown.setdefault(key, refresh) != refresh:
                raise ValueError("Ambiguous DXGI refresh for one present ID")

    # Each successful submission has a separate ID from the most recent
    # displayed image. SyncQPCTime is not the time this image was displayed.
    for epoch, start, end, result, id_hr, sent, hr, seen, refresh, _, _, _ in session["presentation_samples"]:
        observe(epoch, hr, seen, refresh)
        if not lo <= start < hi or result or id_hr or not sent:
            continue
        key = epoch, sent
        if key in identities or start > end or (calls and start <= calls[-1][1]):
            raise ValueError("Ambiguous overlay call history")
        calls.append((start, end, key))
        identities.add(key)
    for epoch, _, hr, seen, refresh, _ in session.get("display_samples", ()):
        observe(epoch, hr, seen, refresh)
    if not calls:
        raise ValueError("No successful calls with IDs")
    starts = [c[0] for c in calls]
    matched = {}
    flagged_modes = {}
    ambiguous = set()
    for row in rows:
        at = int(row["present_start_qpc"])
        if not lo <= at < hi:
            continue
        if pid is None:
            pid = int(row["pid"])
        if int(row["pid"]) != pid or int(row["qpc_frequency"]) != hz or row["dropped"] not in ("1", "0"):
            raise ValueError("Mismatched overlay event stream")
        i = bisect.bisect_right(starts, at)-1
        if i < 0 or at > calls[i][1]:
            continue  # Other chains (e.g. UI) can present concurrently.
        key = calls[i][2]
        if key in matched:
            ambiguous.add(key)
        matched[key] = (row["swap_chain_index"], row["dropped"] == "1")
        if row["dropped"] == "1":
            flagged_modes[key] = row.get("present_mode", "unknown")
    for key in ambiguous:
        del matched[key]
    chains = {}
    for (epoch, _), (chain, _) in matched.items():
        if chains.setdefault(epoch, chain) != chain:
            raise ValueError("Multiple PresentMon chains matched one epoch")
    flagged = {key for key, (_, dropped) in matched.items() if dropped}
    confirmed = identities.intersection(shown)
    # Only adjacent IDs have a known gap. Report it in refreshes, avoiding
    # assumptions about refresh rate or the wall clock of a media sample.
    gaps = {(e, i): shown[e, i]-shown[e, i-1] for e, i in confirmed if (e, i-1) in confirmed}
    if any(g <= 0 for g in gaps.values()):
        raise ValueError("Discontinuous DXGI refresh counters")
    # Report the associated CPU spacings for long display gaps, including
    # back-to-back refreshes on the far side. No inferred time for unseen IDs.
    called = {key: start for start, _, key in calls}
    long_gaps = [dict(epoch=e, frame=i, refreshes=gap, next_refreshes=gaps.get((e, i+1)),
                      submit_gap_ms=(called[e, i]-called[e, i-1])*1000/hz)
                 for (e, i), gap in sorted(gaps.items()) if gap >= 10]
    if flagged_out is not None:
        flagged_out.update(called[k] for k in flagged)
    if confirmed_out is not None:
        confirmed_out.update({called[k]: (*k, shown[k]) for k in confirmed})
    return dict(submitted=len(calls), confirmed=len(confirmed), unresolved=len(calls)-len(confirmed),
                pm_joined=len(matched), ambiguous=len(ambiguous), pm_dropped=len(flagged),
                dropped_but_confirmed=len(flagged & confirmed), media_errors=dict(failures),
                confirmed_by_flag_mode=dict(Counter(flagged_modes[k] for k in flagged & confirmed)),
                long_gaps=long_gaps, adjacent_gaps_refreshes=dict(sorted(Counter(gaps.values()).items())))


def framewarp_audit(session, rows, window):
    """Secondary DXGI evidence only. Never invent a PresentMon display time."""
    lo, hi = window
    hybrid = session["hybrid"]
    real = [a for a, _ in hybrid["api_calls"] if lo <= a < hi]
    fills = [a for a, _ in hybrid["slip"]["calls"] if lo <= a < hi]
    ordered = sorted(real + fills)
    samples = [s for s in session["presentation_samples"] if lo <= s[1] < hi]
    if not ordered or len(set(ordered)) != len(ordered) or [s[1] for s in samples] != ordered:
        raise ValueError("Missing or duplicate DXGI real/fill bracket")
    seen = {}
    dropped = set()
    result = audit(session, rows, window, confirmed_out=seen, flagged_out=dropped)
    result["overlay_hides_session"] = session.get("overlay_hides")
    for name, calls in (("real", real), ("fill", fills)):
        ids = set(calls)
        result[name] = dict(calls=len(ids), confirmed=len(ids.intersection(seen)),
                            flagged=len(ids & dropped),
                            flagged_confirmed=len(ids.intersection(dropped, seen)))
    if "layer_calls" in hybrid["slip"]:
        tags=[a for a in hybrid["slip"]["layer_calls"] if lo<=a<hi]
        if len(set(tags))!=len(tags) or not set(tags).issubset(fills):
            raise ValueError("Invalid recovered fill identity")
        result["layer_fill"]=dict(calls=len(tags),confirmed=len(set(tags)&seen.keys()))
    # Refresh distance is independent of the CPU poll time. Never bridge
    # an unknown ID, a resize, a clock discontinuity or an omitted bracket.
    result["spacing"] = None
    if (result["confirmed"] != len(ordered) or result["pm_joined"] != len(ordered)
            or result["ambiguous"] or result["overlay_hides_session"] != 0):
        return result
    timeline = [seen[a] for a in ordered]
    if any(e != f or j != i+1 or t <= s
           for (e,i,s),(f,j,t) in zip(timeline, timeline[1:])):
        return result
    real_ids = set(real)
    positions = [i for i,a in enumerate(ordered) if a in real_ids]
    pairs = Counter()
    for i,j in zip(positions, positions[1:]):
        if j == i+2:
            a,b,c = (r[2] for r in timeline[i:j+1])
            pairs[f"{b-a}+{c-b}"] += 1
        elif j != i+1:
            raise ValueError("Multiple fills between real displays")
    if len(positions) >= 2:
        result["spacing"] = dict(intervals=len(positions)-1, pairs=dict(pairs),
                                 empty=len(positions)-1-sum(pairs.values()))
    return result


def from_csv(session, path, window, pid=None):
    with Path(path).open(encoding="utf-8-sig", newline="") as stream:
        return audit(session, csv.DictReader(stream), window, pid)


def summarize(directory):
    for path in sorted(Path(directory).glob("*.display.json")):
        key = path.name.removesuffix(".display.json")
        session = json.loads(path.with_name(key+".json").read_text())
        if session.get("presentation_samples"):
            window = json.loads(path.read_text())["qpc_window"]
            yield key, from_csv(session, path.with_name(key+".overlay.csv"), window)


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    print(json.dumps(dict(summarize(parser.parse_args().directory)), indent=2))
