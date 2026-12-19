"""Compare paired display lab reports without inferring visibility from Present returns."""
import argparse
from bisect import bisect_left, bisect_right
from collections import Counter
import csv
import json
from pathlib import Path
from statistics import mean

from scripts.display_lab import cadence, dist


def route(media, trace):
    """Only classify unambiguous observed composition. Promotion needs plane-level evidence."""
    if not trace or not trace.get("displayed") or trace.get("coverage", 0) < .95:
        return "unknown"
    modes = set(trace.get("modes", {}))
    if set(media) == {"0"} and modes == {"4"}:
        return "composed"
    if set(media) == {"1"} and modes == {"8"}:
        return "overlay_indicated_unconfirmed"
    return "unknown"


def correlate(frames, marker_reads, present_rows, returns_s, window, hz, source_rows=None):
    """Match PresentMon starts strictly within the observed application call.

    Frame IDs are encoded on the synthetic card. Source age starts at its
    Present return. Actual display-to-display lag would need a second join.
    """
    lo, hi = window
    entries = [r for r in present_rows if lo <= int(r["present_start_qpc"]) < hi]
    stamps = [int(r["present_start_qpc"]) for r in entries]
    if (len({r["swap_chain_index"] for r in entries}) != 1
            or any(int(r["qpc_frequency"]) != hz for r in entries)
            or any(a >= b for a,b in zip(stamps, stamps[1:]))):
        return {"status": "ambiguous"}
    inputs = {i:source_id for i,_,_,source_id in marker_reads}
    visible, ages, counts = [], [], Counter()
    for i,_,_,_,start,end,ok in frames:
        if not ok or not lo <= start < hi:
            continue
        j = bisect_left(stamps,start)
        if bisect_right(stamps,end)-j != 1:
            counts["ambiguous"] += 1
            continue
        event = entries[j]
        if event["dropped"] == "1":
            counts["dropped"] += 1
            continue
        if not event["until_displayed_ms"] or not 1 <= inputs.get(i,0) <= len(returns_s):
            counts["unmatched"] += 1
            continue
        shown = stamps[j] + float(event["until_displayed_ms"])*hz/1000
        source_id = inputs[i]
        age = (shown/hz - returns_s[source_id-1])*1000
        if not 0 <= age <= 1000 or (visible and (shown <= visible[-1][1] or source_id < visible[-1][0])):
            counts["invalid"] += 1
            continue
        if visible and source_id == visible[-1][0]:
            counts["repeat"] += 1
            continue
        visible.append((source_id,shown))
        ages.append(age)
    complete = (len(visible)>=3 and visible[-1][1]-visible[0][1] >= .8*(hi-lo)
                and not any(counts[t] for t in ("invalid","unmatched","ambiguous")))
    result=dict(status="complete" if complete else "partial", counts=dict(counts),
                matched_unique=len(visible), observed_age_ms=dist(ages),
                displayed_unique=cadence([p for _,p in visible],hz) if complete else None)
    if source_rows is not None and visible:
        # Exactly one source Present per ID. Use the host return as an upper
        # bound on its start. Do not infer a missing start or displayed time.
        returns=[t*hz for t in returns_s]
        if any(b<=a for a,b in zip(returns,returns[1:])):
            raise ValueError("Discontinuous source ID timeline")
        source=[]
        previous=0
        for row in source_rows:
            t=int(row["present_start_qpc"])
            if not lo<=t<hi:
                continue
            index=bisect_left(returns,t)+1
            if index>len(returns) or (previous and index!=previous+1):
                result["base_join"]="ambiguous"
                return result
            previous=index
            if row["dropped"]=="0" and row["until_displayed_ms"]:
                source.append((t+hz*float(row["until_displayed_ms"])/1000,index))
        times=[t for t,_ in source]
        if len(times)<3 or any(b<=a for a,b in zip(times,times[1:])):
            result["base_join"]="unavailable"
            return result
        # Treat timestamps within 0.1 ms of one another as the same refresh.
        advances=[]
        for index,shown in visible:
            j=bisect_right(times,shown+hz*.0001)-1
            if 0<=j<len(source)-1:
                advances.append(source[j][1]-index)
        result["base_join"]="observed" if advances else "unavailable"
        result["source_id_difference"]=dist(advances)
        result["same_base"]=advances.count(0)
        result["outside_common_window"]=len(visible)-len(advances)
    return result


def analyze(folder):
    if (folder/"invalid.txt").exists():
        raise ValueError((folder/"invalid.txt").read_text())
    doc=json.loads((folder/"summary.json").read_bytes())
    settings=doc["settings"]
    groups={}
    skipped={}
    diagnostics={}
    for n in range(settings["rounds"]):
        for arm in settings["arms"]:
            key=f"{n}-{arm}"
            row=doc["runs"].get(key,{})
            if row.get("status")!="ok":
                skipped[key]=row.get("reason","missing trial")
                continue
            timing=json.loads((folder/(key+".json")).read_bytes())
            if timing["output"]!=doc["output"] or timing["arm"]!=arm:
                raise ValueError("Mismatched output or workload")
            trace=row.get("plane")
            diagnostics[key]={"route":route(row["media_samples"],trace)}
            if "composition" in timing:
                from scripts.composition_lab import analyze
                measured=analyze(timing)
                diagnostics[key].update(route=measured["route"],composition=measured)
            if arm.endswith("marker") and trace and trace.get("displayed"):
                source_rows=None
                if row.get("target",{}).get("displayed"):
                    with (folder/(key+"-target.csv")).open(encoding="utf-8-sig",newline="") as f:
                        source_rows=list(csv.DictReader(f))
                with (folder/(key+"-plane.csv")).open(encoding="utf-8-sig",newline="") as f:
                    diagnostics[key]["marker"]=correlate(timing["frames"], timing["reads"],
                        csv.DictReader(f), timing["target_returns_s"], timing["qpc_window"],
                        timing["qpc_frequency"], source_rows)
            groups.setdefault(arm,[]).append(row)
    result={}
    for arm, runs in groups.items():
        def average(*keys):
            values=[]
            for row in runs:
                x=row
                for k in keys:
                    x=x.get(k) if isinstance(x,dict) else None
                if x is None:
                    return None
                values.append(x)
            return round(mean(values),3) if len(values)==settings["rounds"] else None
        # Elapsed GPU query intervals may include contention. Report the
        # fraction covered by valid samples, not hardware utilization.
        gpu_share=None
        if len(runs)==settings["rounds"] and all(r["gpu_interval"]["n"] for r in runs):
            gpu_share=round(mean(r["gpu_interval"]["mean"]*r["gpu_interval"]["n"]
                                 for r in runs)/(10*settings["seconds"]),3)
        result[arm]=dict(runs=len(runs),source_fps=average("source_returns","fps"),
            source_p99=average("source_returns","intervals","p99"),
            display_fps=average("target","displayed","fps"),
            display_p99=average("target","displayed","intervals","p99"),
            overlay_submit_fps=average("overlay_returns","fps"),
            overlay_display_fps=average("plane","displayed","fps"),
            overlay_display_p99=average("plane","displayed","intervals","p99"),
            acquire_to_return_p95=average("arrival_to_return","p95"),
            read_observed_p95=average("read_ready","p95"),gpu_median=average("gpu_interval","p50"),
            gpu_observed_share_pct=gpu_share)
    # A synthetic run cannot authorize an installed Auto profile.
    return dict(settings=settings, results=result, skipped=skipped, diagnostics=diagnostics,
                eligible_for_auto=False,post_blend="unverified")


if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder",type=Path)
    print(json.dumps(analyze(parser.parse_args().folder),indent=2,allow_nan=False))
