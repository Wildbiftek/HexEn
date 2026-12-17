"""Offline occupancy audit of cached, hash-matched signed V81 QHAS runs."""
from collections import Counter, defaultdict
import csv
import mmap

from scripts import v81_trace as trace, v81_profile, gap_graphs as g
from scripts.fidelity_control import q


def histogram(spans, kinds, ticks):
    """Sweep half-open intervals, merging nested or overlapping records on each worker."""
    points = defaultdict(int)
    for tid, ranges in spans.items():
        role = kinds[tid]
        if role not in ("HVX","HMX"):
            continue
        scale = 1 if role == "HVX" else 256
        last = None
        for start, end in sorted(ranges):
            q.require(start < end, "Invalid worker interval")
            if last is not None and end <= last:
                continue
            points[max(last,start) if last is not None else start] += scale
            points[end] -= scale
            last = end
    q.require(ticks > 0 and points, "Missing worker intervals")
    buckets = [Counter(),Counter()]
    prior = min(points)
    active = 0
    for when, delta in sorted(points.items()):
        hmx,hvx = divmod(active,256)
        q.require(hmx <= 1 and hvx <= 8,"Unexpected accelerator topology")
        buckets[hmx][hvx] += when-prior
        active += delta
        prior = when
    gap = ticks-(prior-min(points))
    q.require(active==0 and gap>=0, "Invalid worker timeline")
    buckets[0][0] += gap
    return [[b[i] for i in range(9)] for b in buckets]


def audit(folder):
    report = q.read(folder/"report.json")
    key = "optrace/decoded_qnn_htp_analysis_summary.json"
    q.require(report["usable"] and report["trace"] and q.digest(folder/key)==report["files"][key],
              "Expected a verified trace")
    spans = defaultdict(list)
    work = tail = count = 0
    with (folder/key).open("rb") as f, mmap.mmap(f.fileno(),0,access=mmap.ACCESS_READ) as data:
        info, = trace.rows(data,"htp_overall_summary")
        kinds = {t["tid"]:t["type"] for t in info["htp_resources"]["data"]}
        q.require(Counter(kinds.values())["HVX"]==8 and list(kinds.values()).count("HMX")==1,
                  "Expected eight HVX workers and one HMX")
        for row in trace.rows(data,"htp_op_instances"):
            count += 1
            start,length,tid = row["start_cycle"],row["cycles"],row["tid"]
            q.require(length>=0 and tid in kinds,"Invalid record")
            if length and kinds[tid] in ("HVX","HMX"):
                spans[tid].append((start,start+length))
            if kinds[tid]=="HVX":
                work += length
                dims = row.get("dims")
                if trace.width_proxy(dims):
                    tail += length
    q.require(count==info["htp_nodes"] and work>0,"Truncated trace")
    idle,busy = histogram(spans,kinds,info["timeline_cycles"])
    def mean(dist):
        return sum(n*t for n,t in enumerate(dist))/sum(dist) if sum(dist) else None
    q.require(sum(busy)>0,"No matrix intervals")
    return dict(key=report["key"],binary=report["identity"]["binary"],nodes=count,
                timeline=info["timeline_cycles"],HVX_during_HMX=mean(busy),HVX_outside_HMX=mean(idle),
                eight_during_HMX_pct=100*busy[8]/sum(busy),width_proxy_pct=100*tail/work,
                without_HMX=idle,with_HMX=busy)


def main():
    home=v81_profile.HOME/"dragonfly"
    records=[]
    paths=[]
    for entry in q.read(home/"optrace_8way.json"):
        p=(home/entry["file"]).resolve().parent.parent
        q.require(p.is_relative_to((v81_profile.HOME/"runs").resolve()),"Unknown trace source")
        paths.append(p)
        result=audit(p)
        label=entry["label"].split(" · ")[-1]
        if entry["graph"]=="g_544" and q.read(p/"report.json")["clean"]["inputs"][0]["info"]["dimensions"][1]==328:
            options={"A544x328-O2":g.source(328)[0],"A544x328-inner10":g.path(328,"inner10")}
            label,=[k for k,v in options.items() if v and q.digest(v/"context/context.bin")==result["binary"]]
        records.append(dict(label=label,**result))
        print(label,round(result["HVX_during_HMX"],3),round(result["HVX_outside_HMX"],3),
              round(result["eight_during_HMX_pct"],2),round(result["width_proxy_pct"],2),flush=True)
    q.require(len({r["label"] for r in records})==len(records)==8,"Expected eight distinct control labels")
    trace.trace_report(paths,home/"signed_review.html",[r["label"] for r in records],
                       overlap_by_key={r["key"]:r for r in records})
    q.save(home/"overlap.json",records)
    with (home/"overlap.csv").open("w",newline="",encoding="utf8") as f:
        writer=csv.DictWriter(f,fieldnames=list(records[0]))
        writer.writeheader()
        writer.writerows(records)


if __name__ == "__main__":
    main()
