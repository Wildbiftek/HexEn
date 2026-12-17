"""Pair a private A544 timing record with its exact control and compiled artifacts."""
import argparse
import csv
import math
from pathlib import Path
import statistics
import re

from scripts import fidelity_control as control, gap_graphs as graphs, gap_replay
from scripts.qk_campaign import HOME
from scripts.fidelity_control import q


def decide(stock,trial,baseline_spill,spill,exact):
    """Summarize observed pairs. Preserve missing power evidence and prohibit promotion."""
    q.require(len(stock)==len(trial)>=4 and len(stock)%2==0,"Need complete matched rounds")
    for row in stock+trial:
        q.require(all(math.isfinite(row[k]) and row[k]>0 for k in ("median","p95")),"Invalid times")
    a=[v["median"] for v in stock]
    b=[v["median"] for v in trial]
    base,run=statistics.median(a),statistics.median(b)
    p95=statistics.median(v["p95"] for v in trial)
    changes=[100*(1-t/s) for s,t in zip(a,b)]
    wins=sum(x>0 for x in changes)
    gain=100*(1-run/base)
    reasons=[]
    if not exact:
        reasons.append("output differs")
    if gain<1 or wins*4<len(a)*3:
        reasons.append("no consistent 1% gain")
    if p95>statistics.median(v["p95"] for v in stock):
        reasons.append("higher p95")
    if spill>baseline_spill:
        reasons.append("more spill")
    return dict(median_ms=run,p95_ms=p95,gain_pct=gain,wins=wins,pairs=len(changes),
                min_gain_pct=min(changes),max_gain_pct=max(changes),spill_MiB=spill/2**20,
                exact=exact,energy_mJ=None,decision=", ".join(reasons) or "diagnostic pass only")


def find_bundle(height,label,digest):
    q.require(re.fullmatch("[a-z0-9+]+",label),"Unrecognized trial label")
    if label=="stock":
        roots=[graphs.source(height)[0]]
    else:
        roots=[*list((HOME/str(height)/label).glob("*/receipt.json"))]
        roots=[r.parent for r in roots]
        older=graphs.path(height,label)
        if older:
            roots.append(older)
    for folder in roots:
        receipt=q.read(folder/"receipt.json")
        if receipt["binary_sha"]==digest and control.ready(folder,receipt["key"]):
            return folder
    raise ValueError("Stale or missing "+label)


def summary(record):
    meta=record["meta"]
    q.require(record["key"]==control.key(meta),"Timing identity mismatch")
    q.require(meta["calls"]>=20 and meta["rounds"]>=4,"Insufficient timing data")
    height=meta["height"]
    expected=meta["inputs"]["raw"]
    q.require(len(expected)>=4,"Short parity input list")
    checks={}
    for label,digest in meta["contexts"].items():
        folder=find_bundle(height,label,digest)
        compiled=q.read(folder/"compile.json")["compiled_htp"]
        q.require(len(compiled)==1,"Compare monoliths only")
        htp,=compiled.values()
        q.require(htp["optimization_level"]==(3 if height in graphs.REALTIME else 2) and htp["dlbc"]==1,
                  "Mismatched compiler options")
        samples=record["samples"][label]
        q.require(len(samples)==meta["rounds"] and all(len(s["times"])==meta["calls"] and s["warmup"]==10
                  and not s["copy"] for s in samples),"Incomplete replay")
        q.require(gap_replay.summary(samples,expected)==record["arms"][label],"Summary disagrees with recorded samples")
        checks[label]=htp["spill_fill_buffer_bytes"]
    q.require(record["arms"]["stock"]["exact"],"Stock differs")
    def totals(label):
        return [r["total"] for r in record["samples"][label]]
    result=[]
    for label,spill in checks.items():
        row=decide(totals("stock"),totals(label),checks["stock"],spill,record["arms"][label]["exact"])
        if label=="stock":
            row["decision"]="control"
        result.append(dict(label=label,**row))
    return result


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("record",type=Path,help="Private campaign timing results.json")
    ap.add_argument("--optrace",nargs="+",help="Collect separate matched traces for exact replay arms")
    args=ap.parse_args()
    q.require(args.record.resolve().is_relative_to((HOME/"timing").resolve()),"Use private campaign timing records")
    record=q.read(args.record)
    rows=summary(record)
    out=args.record.parent
    q.save(out/"comparison.json",rows)
    with (out/"comparison.csv").open("w",newline="") as f:
        w=csv.DictWriter(f,fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)
    for row in rows:
        print(row["label"],round(row["median_ms"],3),round(row["p95_ms"],3),row["decision"])

    if args.optrace:
        from scripts import v81_profile, v81_trace
        labels=list(dict.fromkeys(["stock",*args.optrace]))
        exact={r["label"] for r in rows if r["exact"]}
        q.require(set(labels)<=exact,"Trace only exact replay arms")
        meta=record["meta"]
        paths=[]
        with control.device():
            for label in labels:
                bundle=find_bundle(meta["height"],label,meta["contexts"][label])
                path,profile=v81_profile.profile(bundle,trace=True)
                if label=="stock":
                    baseline=profile
                v81_profile.comparison(baseline,profile,path)
                paths.append(path)
        for path in paths:
            v81_trace.summarize(path)
        v81_trace.trace_report(paths,out/"trace.html",labels)
        print(out/"trace.html")


if __name__=="__main__":
    main()
