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


def opportunities(session, seen, window):
    """Credit only a bound real/optional pair. Unmapped guides remain unknown."""
    h=session["hybrid"]
    records=h.get("opportunities",[])
    real=[t for t,_ in h["api_calls"]]
    fills=[t for t,_ in h["slip"]["calls"]]
    if not records or any(len(row)!=5 for row in records):
        raise ValueError("Missing opportunity records")
    if ([a for a,_,_,_,_ in records if a]!=real or [b for _,b,_,_,_ in records if b]!=fills
            or len(set(real+fills))!=len(real)+len(fills)):
        raise ValueError("Opportunity identity mismatch")
    stages,usable,live,missed=Counter(),Counter(),Counter(),Counter()
    perspective=set(h["slip"].get("lens_indices",[]))
    if (len(perspective)!=len(h["slip"].get("lens_indices",[])) or
            any(type(i)!=int or not 0<=i<len(records) or records[i][2]<10 for i in perspective)):
        raise ValueError("Unbound observer perspective prediction")
    depth={}
    for i,done in h["slip"].get("depth_tags",[]):
        if (type(i)!=int or type(done)!=int or done<=0 or i in depth or i in perspective or
                not 0<=i<len(records) or records[i][2]<10 or not session.get("warp_depth")):
            raise ValueError("Unbound observer depth prediction")
        depth[i]=done
    # Bound the observer's finish against the same first-refresh-minus-1ms
    # cutoff used by the 120 Hz player. SyncQPC timestamps refer to sync ticks,
    # so only interpolate between two observed ticks in a continuous epoch.
    clocks={}
    if depth:
        for e,start,_,_,_,_,hr,_,_,tick,qpc,_ in session["presentation_samples"]:
            if not hr and tick and 0<qpc<=start:
                clocks.setdefault(e,set()).add((tick,qpc))
        clocks={e:sorted(samples) for e,samples in clocks.items()}
    def readiness(e,t,done):
        samples=clocks.get(e,[])
        at=bisect.bisect_left(samples,(t+1,))
        if not 0<at<len(samples):
            return "unknown"
        x,a=samples[at-1]
        y,b=samples[at]
        hz=session["qpc_frequency"]
        if y-x>8 or not 8.2<=(b-a)*1000/((y-x)*hz)<=8.5:
            return "unknown"
        return "early" if done+hz/1000<a+(t+1-x)*(b-a)/(y-x) else "late"
    recovered,empty,history=Counter(),Counter(),Counter()
    timing={k:Counter() for k in ("early","late","unknown")}
    added,available=Counter(),Counter()
    unscored=confirmed=0
    lo,hi=window
    for i,(a,b,shadow,actual,why) in enumerate(records):
        if (not why or type(shadow)!=int or type(actual)!=int or
                min(shadow,actual)<-1 or max(shadow,actual)>15 or
                (why=="submitted")!=bool(b) or (b and (actual<10 or not a or b<=a or
                (i+1<len(records) and records[i+1][0] and b>=records[i+1][0])))):
            raise ValueError("Inconsistent motion decision")
        if not lo<=a<hi or not a:
            continue
        stages[why]+=1
        unscored+=shadow<0
        if actual>=10:
            live[why]+=1
        if b in seen and b:
            confirmed+=1
        if shadow<10:
            continue
        usable[why]+=1
        if i in perspective:
            added[why]+=1
        if i in depth:
            recovered[why]+=1
        if b or i+1==len(records):
            continue
        other=records[i+1][0]
        if a in seen and other in seen and lo<=other<hi:
            e,j,t=seen[a]
            f,k,u=seen[other]
            if e==f and k==j+1 and u-t==4:
                missed[why]+=1
                if i in perspective:
                    available[why]+=1
                if i in depth and session.get("overlay_hides")==0:
                    empty[why]+=1
                    status=readiness(e,t,depth[i])
                    timing[status][why]+=1
                    # Three live samples are necessary for two intervals.
                    # They do not guarantee comparable cadence or a free GPU.
                    if status=="early" and i>=2 and all(lo<=r[0]<hi and r[3]>=0 for r in records[i-2:i+1]):
                        history[why]+=1
    return dict(all_frames=dict(stages),unmapped=unscored,shadow_supported=dict(usable),
                depth=dict(added=dict(recovered),four_tick=dict(empty),early_three_live=dict(history),
                           **{k:dict(v) for k,v in timing.items()}),
                perspective_added=dict(added),perspective_empty=dict(available),
                live_supported=dict(live),empty_four_tick=dict(missed),confirmed=confirmed)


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
    if session.get("warp_audit"):
        result["opportunities"]=opportunities(session,seen,window)
    result["overlay_hides_session"] = session.get("overlay_hides")
    for name, calls in (("real", real), ("fill", fills)):
        ids = set(calls)
        result[name] = dict(calls=len(ids), confirmed=len(ids.intersection(seen)),
                            flagged=len(ids & dropped),
                            flagged_confirmed=len(ids.intersection(dropped, seen)))
    lens=set()
    if session.get("warp_perspective"):
        tags=hybrid["slip"]["lens_calls"]
        if (len(tags)>hybrid["slip"]["lens"][-1] or len(set(tags))!=len(tags)
                or not set(tags).issubset(hybrid["slip"]["layer_calls"])):
            raise ValueError("Unbound perspective fill")
        lens=set(tags).intersection(fills)
        result["perspective_fill"]=dict(calls=len(lens),confirmed=len(lens & seen.keys()))
    depth=set()
    if session.get("warp_depth"):
        s=hybrid["slip"]
        tags=s["depth_calls"]
        if (len(tags)>s["live_scaled"][-1] or len(set(tags))!=len(tags) or
                set(tags).intersection(s["lens_calls"]) or not set(tags).issubset(s["layer_calls"])):
            raise ValueError("Unbound depth fill")
        depth=set(tags).intersection(fills)
        result["depth_fill"]=dict(calls=len(depth),confirmed=len(depth & seen.keys()))
    retry=set()
    if "retry_calls" in hybrid["slip"]:
        tags=hybrid["slip"]["retry_calls"]
        if (len(tags)>hybrid["slip"]["retry_matches"] or len(tags)!=len(set(tags))
                or not set(tags).issubset(t for t,_ in hybrid["slip"]["calls"])):
            raise ValueError("Invalid protected retry identity")
        retry=set(tags).intersection(fills)
        result["retry_fill"]=dict(calls=len(retry),confirmed=len(retry & seen.keys()))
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
    recovered = Counter()
    lens_pairs = Counter()
    depth_pairs = Counter()
    for i,j in zip(positions, positions[1:]):
        if j == i+2:
            a,b,c = (r[2] for r in timeline[i:j+1])
            pairs[f"{b-a}+{c-b}"] += 1
            if ordered[i+1] in depth:
                depth_pairs[f"{b-a}+{c-b}"] += 1
            if ordered[i+1] in lens:
                lens_pairs[f"{b-a}+{c-b}"] += 1
            if ordered[i+1] in retry:
                recovered[f"{b-a}+{c-b}"] += 1
        elif j != i+1:
            raise ValueError("Multiple fills between real displays")
    if len(positions) >= 2:
        if "depth_fill" in result:
            result["depth_fill"]["pairs"]=dict(depth_pairs)
        if "perspective_fill" in result:
            result["perspective_fill"]["pairs"]=dict(lens_pairs)
        if "retry_fill" in result:
            result["retry_fill"]["pairs"]=dict(recovered)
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
