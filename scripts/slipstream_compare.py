"""Compare the r9 Glass player with the current checkout on identical local input."""
import argparse
import math
from pathlib import Path
from statistics import median
import tempfile

from scripts import benchmark_mode_history as history
from scripts.fidelity_control import q, device, bundle, tools, ROOT


def compare(pairs):
    q.require(len(pairs) >= 2 and len(pairs) % 2 == 0, "Use complete reversed pairs")
    result = {}
    jobs = pairs[0]["r9"]
    q.require(jobs and all(set(p)=={"r9","source"} and
              all(set(r)==set(jobs) for r in p.values()) for p in pairs), "Unmatched jobs")
    for name, control in jobs.items():
        rows = {label:[p[label][name] for p in pairs] for label in ("r9","source")}
        q.require(control["hashes"] and all(r["work"]==control["work"] and r["hashes"]==control["hashes"]
                  for group in rows.values() for r in group), "Output changed at "+name)
        result[name] = dict(work=control["work"])
        for metric in ("compose","processing","qnn"):
            values = {label:[row[metric] for row in group] for label,group in rows.items()}
            n = len(values["r9"][0])
            q.require(n and all(len(seq)==n and all(math.isfinite(x) and x>0 for x in seq)
                              for group in values.values() for seq in group), "Unmatched samples")
            stats = {}
            for label, group in values.items():
                stats[label] = dict(median=median(median(seq) for seq in group),
                                    p95=median(sorted(seq)[math.ceil(.95*n)-1] for seq in group))
            stats["wins"] = sum(median(b)<median(a) for a,b in zip(values["r9"],values["source"]))
            result[name][metric] = stats
    return result


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--frames-list", type=Path, required=True)
    ap.add_argument("--rounds", type=int, default=4)
    ap.add_argument("--count", type=int, default=24)
    ap.add_argument("--threads", type=int, default=8, choices=range(4,9))
    ap.add_argument("--targets", action="store_true", help="Only A384 and B512 single and double")
    ap.add_argument("--focus", action="store_true", help="Compare foveated modes")
    args = ap.parse_args()
    if args.rounds<2 or args.rounds%2 or args.count<4 or (args.targets and args.focus):
        ap.error("Use even rounds, at least four samples and one preset selection")
    data = history.split(args.frames_list)
    dataset = history.validate_split(data)
    frames = next(iter(data["validation"].values()))
    exes = {v:history.player(v) for v in ("r9","source")}
    hashes = {k:q.digest(e) for k,e in exes.items()}
    env = tools()[1]
    history.HOME.mkdir(parents=True, exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix="paired-", dir=history.HOME))
    print(folder.relative_to(ROOT), flush=True)
    with device():
        for family in "ba":
            selected = (["1x_384"] if family=="a" else ["1x_512","2x_512"]) if args.targets else None
            record = dict(dataset=dataset, players=hashes, threads=args.threads, rounds=[],
                          graph=q.digest(bundle(family)/"context/context.bin"))
            for idx in range(args.rounds):
                pair = {}
                for label in q.order(list(exes),idx):
                    exe = exes[label]
                    pair[label] = history.replay(exe,env,family,frames,idx%2,args.focus,
                                                 threads=args.threads,selected=selected,count=args.count,warm=8)
                    q.require(hashes[label]==q.digest(exe), "Executable changed")
                    print(family,idx,label,len(pair[label]),flush=True)
                record["rounds"].append(pair)
                q.save(folder/(family+".json"),record)
            q.require(record["graph"]==q.digest(bundle(family)/"context/context.bin"), "Model changed")
            result = compare(record["rounds"])
            q.save(folder/(family+"-summary.json"),result)
            for name,row in result.items():
                print(family,name,*(round(row["processing"][v]["median"],3) for v in exes),
                      "ms, compose wins", row["compose"]["wins"],flush=True)


if __name__ == "__main__":
    main()
