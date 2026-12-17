"""Recheck private replay records and produce a side-by-side decoder comparison."""
from pathlib import Path
import argparse
import csv
import math
import re

from scripts.decoder_study import HOME, CONTROLS, g, q, gap_replay, decide


def verify(record, history=None):
    meta = record["meta"]
    height = meta["height"]
    q.require(record["key"] == g.c.key(meta) and height in CONTROLS, "Timing identity mismatch")
    expected = meta["inputs"]["raw"]
    q.require(len(expected) == 4 and meta["calls"] >= 20 and meta["rounds"] >= 4
              and meta["rounds"]%2 == 0, "Short replay")
    samples = record["samples"]
    spill = {}
    contexts = {}
    identities = []
    for label, binary in meta["contexts"].items():
        if label == "stock":
            home = g.source(height)[0] if height == 288 else g.path(height, CONTROLS[height])
            q.require(home is not None and q.read(home/"receipt.json")["binary_sha"] == binary,
                      "Reference was replaced")
        else:
            q.require(re.fullmatch(r"(base|group|pack|mid|deep|middeep|wide|(?:qkv|head|scale)(?:\+(?:qkv|head|scale))*)",label),
                      "Unexpected decoder label")
            root = HOME/str(height)/label
            candidates = [p.parent for p in root.glob("*/receipt.json")
                          if q.read(p)["binary_sha"] == binary]
            home = next((p for p in candidates if g.c.ready(p,g.c.key(q.read(p/"build.json")))),None)
            q.require(home is not None, "Missing or stale build")
            build = q.read(home/"build.json")
            q.require(build["mode"] == label and build["height"] == height, "Mismatched build")
            identities.append({k:v for k,v in build.items() if k not in ("mode","interior")})
        contexts[label] = home
        compiled, = q.read(home/"compile.json")["compiled_htp"].values()
        q.require(compiled["optimization_level"] == (2 if height == 328 else 3)
                  and compiled["dlbc"] and compiled["hvx_threads"] == 8, "Compiler policy mismatch")
        spill[label] = compiled["spill_fill_buffer_bytes"]
        rows = samples[label]
        q.require(len(rows) == meta["rounds"], "Incomplete pair")
        for row in rows:
            times = sorted(row["times"])
            n = len(times)
            q.require(n == meta["calls"] and row["warmup"] == 10 and not row["copy"]
                      and len(row["hashes"]) == 4 and all(math.isfinite(t) and t>0 for t in times)
                      and row["total"]["median"] == times[n//2]
                      and row["total"]["p95"] == times[int((n-1)*.95)], "Invalid timing sample")
        q.require(record["arms"][label] == gap_replay.summary(rows,expected), "Inconsistent summaries")
    q.require(identities and all(x == identities[0] for x in identities), "Unmatched build settings")
    q.require(all(record["arms"][k]["exact"] for k in ("stock","base")), "Reference output mismatch")
    def totals(m):
        return [s["total"] for s in samples[m]]
    summary = []
    for label, allocation in spill.items():
        result = decide(totals("base"),totals(label),spill["base"],allocation,record["arms"][label]["exact"])
        if label in ("base","stock"):
            result["decision"] = "fresh control" if label=="base" else "retained control"
        else:
            other = decide(totals("stock"),totals(label),spill["stock"],allocation,result["exact"])
            if other["decision"] != "diagnostic pass only" and result["decision"] == "diagnostic pass only":
                result["decision"] = "vs retained control, "+other["decision"]
        summary.append(dict(grid={256:"A448",288:"A512",328:"A544"}[height],schedule=label,
                            **result,record=record["key"],history=None))
    if history and height in g.REALTIME:
        from scripts import gap_screen
        width = g.REALTIME[height]
        base = g.source(height)[0]
        frames = [p for v in history["validation"].values() for p in v][:4]
        q.require(gap_replay.inputs(height,frames)[1] == meta["inputs"],"Different validation data")
        trials = [row for row in summary if row["schedule"] not in ("stock","base") and row["exact"]]
        fastest = min(trials,key=lambda r:r["median_ms"],default=None)
        checks = {}
        for row in trials:
            if row is fastest or row["decision"] == "diagnostic pass only":
                label = row["schedule"]
                trial = contexts[label]
                ops,_ = q.load_graph(trial/"graphs"/f"g_{width}")
                status = gap_screen.isolated_check(width,base,trial,label,len(ops),history)
                checks[label] = status
                row["history"] = status["tier"]
                if status["tier"] != "byte-matched":
                    row["decision"] += ", history mismatch"
                print(width,label,"history",status["tier"],status["frames"],flush=True)
        q.save(HOME/"timing"/record["key"][:20]/"history.json",checks)
    return summary


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("folders",nargs="+",help="Timing directory IDs from decoder_study")
    ap.add_argument("--history", type=Path, help="Check the fastest exact real-time schedules against player history")
    args = ap.parse_args()
    history = None
    if args.history:
        history = gap_replay.player.split(args.history)
        gap_replay.player.validate_split(history)
    rows = []
    for name in args.folders:
        q.require(re.fullmatch("[a-f0-9]{20}",name),"Use private timing IDs")
        record = q.read(HOME/"timing"/name/"results.json")
        q.require(record["key"].startswith(name), "Wrong timing folder")
        rows.extend(verify(record,history))
    q.save(HOME/"comparison.json",rows)
    with (HOME/"comparison.csv").open("w",encoding="utf8",newline="") as stream:
        writer = csv.DictWriter(stream,fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    for r in rows:
        print(r["grid"],r["schedule"],round(r["median_ms"],3),round(r["p95_ms"],3),
              r["spill_MiB"],r["exact"],r["decision"])


if __name__ == "__main__":
    main()
