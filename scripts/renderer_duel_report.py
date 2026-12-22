"""Join generated source IDs, actual API calls, PresentMon and gross rail samples."""
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
import json
import math
from pathlib import Path
from statistics import median

from scripts.benchmark_sustained_session import window_power


def dist(values):
    a=sorted(values)
    if not a or not all(math.isfinite(x) for x in a):
        raise ValueError("Invalid timings")
    return {f"p{p}":round(a[math.ceil(len(a)*p/100)-1],4) for p in (50,95,99)}


def history(row, events, *, submissions_only=False):
    """Only a Present *inside* the recorded call is eligible. No nearest-event fill."""
    hz=row["hz"]
    lo,hi=row["start_qpc"]+hz,row["end_qpc"]-2*hz
    ids=row["source_ids"]
    starts=row["present_qpc"]
    ends=row["return_qpc"]
    if not (hz>0 and lo<hi and len(starts)==len(ends)==len(ids)
            and all(a<=b for a,b in zip(starts,ends))
            and all(a<b for a,b in zip(ends,starts[1:]))):
        raise ValueError("Invalid call ranges")
    eligible={i for i,t in enumerate(starts) if lo<=t<hi}
    if (any(type(i) is not int or not 1<=i<=len(row["source_trace_s"]) for i in ids)
            or any(a>b for a,b in zip(ids,ids[1:]))):
        raise ValueError("Invalid source sequence")
    # These boundaries exist on both backends, regardless of Windows drop
    # attribution. Keep them separate from actual display timestamps.
    submitted={}
    for i in sorted(eligible):
        source=ids[i]
        sample=row["source_trace_s"][source-1][1]*1000
        submit=row["submit_qpc"][i]*1000/hz
        complete=row["fence_qpc"][i]*1000/hz
        if not 0<sample<=row["drain_ms"][i]<=submit<=complete:
            raise ValueError("Invalid GPU timing")
        submitted.setdefault(source,dict(id=source,submit_age=submit-sample,fence_age=complete-sample))
    duration = (hi-lo)/hz
    work = dict(submissions=list(submitted.values()), submitted_unique_s=len(submitted)/duration,
                submit_age=dist(f["submit_age"] for f in submitted.values()),
                fence_age=dist(f["fence_age"] for f in submitted.values()))
    if submissions_only:
        return work
    streams=defaultdict(dict)
    for e in events:
        if int(e["pid"])!=row["pid"] or int(e["qpc_frequency"])!=hz:
            raise ValueError("Wrong counter stream")
        t=int(e["present_start_qpc"])
        i=bisect_right(starts,t)-1
        if i not in eligible or t>ends[i]:
            continue
        chain=streams[e["swap_chain_index"]]
        if i in chain:
            raise ValueError("Ambiguous Present")
        chain[i]=e
    choices=[s for s in streams.values() if len(s)>=.97*len(eligible)]
    if len(choices)!=1 or len(eligible)<20:
        raise ValueError(f"No single well-covered swapchain {len(eligible)} vs {[len(s) for s in streams.values()]}")
    frames=[]
    modes=Counter()
    dropped=0
    # Keep Windows event and DXGI confirmation populations separate.
    dxgi={}
    if "submitted_ids" in row:
        sent=[v for v in row["submitted_ids"] if v]
        if (len(sent)!=len(set(sent)) or any(len(row[k])!=len(ids) for k in
                ("submitted_ids","seen_ids","seen_refresh"))):
            raise ValueError("Invalid DXGI counters")
        for i,t in zip(row["seen_ids"],row["seen_refresh"]):
            if i and t and dxgi.setdefault(i,t)!=t:
                raise ValueError("Ambiguous DXGI refresh")
    gaps=Counter()
    for i in sorted(eligible):
        if not dxgi or i-1 not in eligible:
            continue
        a,b=row["submitted_ids"][i-1:i+1]
        if a in dxgi and b in dxgi and b==a+1:
            if dxgi[b]<=dxgi[a]:
                raise ValueError("Discontinuous refresh count")
            gaps[dxgi[b]-dxgi[a]]+=1
    confirmations=Counter()
    for i,e in sorted(choices[0].items()):
        modes[e["present_mode"]]+=1
        if dxgi and row["submitted_ids"][i] in dxgi:
            confirmations["flagged" if e["dropped"]=="1" else "shown"]+=1
        if e["dropped"]=="1":
            dropped+=1
            continue
        if e["dropped"]!="0" or not e["until_displayed_ms"]:
            raise ValueError("Unknown display status")
        delay=float(e["until_displayed_ms"])
        display=int(e["present_start_qpc"])*1000/hz+delay
        admit,sample,present=row["source_trace_s"][ids[i]-1]
        drain=row["drain_ms"][i]
        queue=row["submit_qpc"][i]*1000/hz
        if not (0<=delay<1000 and 0<admit<=sample<=present<=drain/1000
                and drain<=queue<=display and (not frames or display>frames[-1]["display_ms"])):
            raise ValueError("Inconsistent frame chronology")
        frames.append(dict(id=ids[i], index=i, display_ms=display, age=display-1000*sample,
                           admission_age=display-1000*admit, source_ms=drain-1000*sample,
                           prepare_ms=queue-drain, post_ms=display-queue, present_ms=delay))
    if len(frames)<20:
        raise ValueError("Insufficient displays")
    distinct=len({f["id"] for f in frames})
    return dict(adjacent_dxgi_refreshes=dict(gaps), **work,
                dxgi_confirmed=dict(confirmations),expected=len(eligible),matched=len(choices[0]),modes=dict(modes),dropped=dropped,
                unique_s=distinct/duration,display_s=len(frames)/duration,frames=frames,
                interval_ms=dist(b["display_ms"]-a["display_ms"] for a,b in zip(frames,frames[1:])),
                **{k:dist(f[k] for f in frames) for k in ("age","admission_age","source_ms","prepare_ms","post_ms","present_ms")})


def power_metrics(row, power):
    """Use actual sensor endpoints and the submissions between those readings."""
    hz = row["hz"]
    start, end = [row["epoch_offset_ms"] + row[k]*1000/hz for k in ("start_qpc", "end_qpc")]
    rails = {"SOC", "NPU", "GPU"}
    points = sorted({s["ts"] for s in power if start+1000 <= s["ts"] <= end-2000
                     and rails <= s.get("power_mw", {}).keys()
                     and all(s.get("rail_ts", {}).get(k, s["ts"]) == s["ts"] for k in rails)})
    if (len(points) < 4 or points[0] > start+2200 or points[-1] < end-3200
            or max(b-a for a,b in zip(points, points[1:])) > 1500):
        raise ValueError("Missing stable power coverage")
    a, b = points[0], points[-1]
    stats = window_power(power, (a,b))
    if not rails <= stats.keys() or any(abs(stats[k]["covered_s"]*1000-(b-a)) > 1 for k in rails):
        raise ValueError("Incomplete power rails")
    if any(v.get("resets",0) for v in stats.values()):
        raise ValueError("Power counters reset")
    ids = {i for i,t in zip(row["source_ids"], row["submit_qpc"])
           if a <= row["epoch_offset_ms"] + t*1000/hz < b}
    if not ids:
        raise ValueError("No submissions between sensor readings")
    return dict(rails_w={k:v["mean_w"] for k,v in stats.items()},
                power_window_ms=[a-start,b-start], power_distinct_submissions=len(ids),
                soc_mj_per_submission=1000*stats["SOC"]["energy_j"]/len(ids),
                rail_coverage={k:round(v["covered_s"]*1000/(b-a),4) for k,v in stats.items()})


def analyze(path, power, *, submissions_only=False):
    row=json.loads(path.read_bytes())
    passes={"2x_320_384":2,"1x_384":1}[row["preset"]]
    if ((row["trace_error"] and not submissions_only) or row["live_qualified"] or row["warmup_calls"]!=passes
        or row["npu_calls"]!=passes*len(row["source_ids"]) or not row["changed_pixels"]):
        raise ValueError("Incomplete trial")
    if submissions_only:
        metrics = history(row, (), submissions_only=True)
    else:
        with path.with_suffix(".csv").open(encoding="utf-8-sig",newline="") as stream:
            metrics=history(row,csv.DictReader(stream))
    metrics.update(oracle_max_abs=row.get("oracle_max_abs"), **power_metrics(row,power),
                   source_hz=row["source_present_hz"],api=row["api"],
                   scene=row["scene"],scope=[row["adapter_luid"],row["preset"],
                          "grouped" if row["scene"] in ("fine","coarse","small") else row["scene"],row["white"],row["hz"]])
    return metrics


def pair(a,b):
    if a["scope"]!=b["scope"]:
        raise ValueError("Different adapter, scene, preset or white level")
    def first(r):
        # Retain the first actual display of each generated source ID.
        frames={}
        for f in r["frames"]:
            frames.setdefault(f["id"],f)
        return frames
    aa,bb=first(a),first(b)
    common=sorted(aa.keys() & bb.keys())
    if len(common)<20:
        return dict(n=len(common),reason="Insufficient common source IDs",passed=False)
    delta=[bb[i]["age"]-aa[i]["age"] for i in common]
    sa,sb=({r["id"]:r for r in m["submissions"]} for m in (a,b))
    sent=sorted(sa.keys() & sb.keys())
    return dict(n=len(common),ids=common,delta_ms=delta,median_delta_ms=median(delta),
                submitted_pairs=len(sent),submitted_ids=sent,
                median_fence_delta_ms=median(sb[i]["fence_age"]-sa[i]["fence_age"] for i in sent),
                median_submit_delta_ms=median(sb[i]["submit_age"]-sa[i]["submit_age"] for i in sent),
                faster=sum(x<0 for x in delta)/len(delta),
                p95_gain=1-b["age"]["p95"]/a["age"]["p95"],
                energy_gain=1-b["soc_mj_per_submission"]/a["soc_mj_per_submission"],
                source_ratio=b["source_hz"]/a["source_hz"],rate_ratio=b["submitted_unique_s"]/a["submitted_unique_s"])


def submission_report(folder):
    """Independent diagnostics for incomplete display traces. Never score a winner."""
    power = json.loads((folder/"power.json").read_bytes())
    runs = {}
    for path in sorted(folder.glob("[01]-*.json")):
        m = analyze(path, power, submissions_only=True)
        runs[path.stem] = m
        print(path.stem, "submissions only", round(m["submitted_unique_s"], 2),
              m["submit_age"]["p50"], m["fence_age"]["p50"], m["rails_w"]["SOC"],
              round(m["soc_mj_per_submission"], 2))
    if not runs:
        raise ValueError("No measurements")
    result = dict(installable=False, display_evaluated=False, runs=runs)
    (folder/"submissions.json").write_text(json.dumps(result, indent=2), encoding="utf-8")


def report(folder):
    power=json.loads((folder/"power.json").read_bytes())
    data={}
    for path in sorted(folder.glob("[01]-*.json")):
        m=analyze(path,power)
        data[path.stem]=m
        print(path.stem,m["matched"],m["dropped"],m["modes"],
              *[round(x,2) for x in (m["submitted_unique_s"],m["age"]["p50"],m["age"]["p95"],m["interval_ms"]["p95"],
              m["source_ms"]["p50"],m["prepare_ms"]["p50"],m["post_ms"]["p50"],
              m["rails_w"]["SOC"],m["soc_mj_per_submission"])])
    plan_path=folder/"plan.json"
    if not data:
        raise ValueError("No measurements")
    if plan_path.exists():
        plan=json.loads(plan_path.read_bytes())
        arms=plan["arms"]
        rounds=plan["rounds"]
        from scripts.soc_scope import fingerprint
        if fingerprint(plan["scope"])!=plan["key"] or rounds not in (1,2):
            raise ValueError("Invalid run scope")
    else:
        # Older captures have no plan and cannot qualify a policy.
        arms=sorted({key.split("-",1)[1] for key in data},key=lambda x:(x!="dx12",x))
        rounds=2 if any(key.startswith("1-") for key in data) else 1
        plan=None
    if set(data)!={f"{i}-{arm}" for i in range(rounds) for arm in arms}:
        raise ValueError("Incomplete comparison")
    result=dict(runs=data,plan=plan,installable=False,comparisons={})
    for arm in arms[1:]:
        comparisons=[]
        for i in range(rounds):
            a,b=data[f"{i}-{arms[0]}"],data[f"{i}-{arm}"]
            stats=pair(a,b)
            if "reason" not in stats:
                stats["passed"]=(all(m["oracle_max_abs"] is not None and 0<=m["oracle_max_abs"]<=.002
                                      and m["matched"]==m["expected"] and not m["dxgi_confirmed"].get("flagged",0)
                                      for m in (a,b))
                                  and stats["median_delta_ms"]<=0 and stats["p95_gain"]>=.05
                                  and stats["energy_gain"]>=0 and stats["rate_ratio"]>=.97
                                  and stats["source_ratio"]>=.97 and b["dropped"]<=a["dropped"]
                                  and b["interval_ms"]["p95"]<=1.1*a["interval_ms"]["p95"])
            comparisons.append(stats)
        passed=bool(plan and rounds==2 and all(x["passed"] for x in comparisons))
        result["comparisons"][arm]=dict(reference=arms[0],rounds=comparisons,passed=passed)
        print(arm,"vs",arms[0],"screen",passed,[(x.get("n"),x.get("median_delta_ms")) for x in comparisons])
    (folder/"display.json").write_text(json.dumps(result,indent=2),encoding="utf-8")
    return data


if __name__=="__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--submissions-only", action="store_true")
    args = parser.parse_args()
    (submission_report if args.submissions_only else report)(args.folder)
