"""Measure clean contexts and replay signed renders privately, with separate policy scoring."""
from pathlib import Path
from functools import lru_cache
import argparse
import time

from scripts import fidelity_player as player, fidelity_numbers as metrics, fidelity_cliff as cliff
from scripts import fidelity_search as search, fidelity_control as c
from scripts.fidelity_control import q,HOME,key

ROOT=HOME/"validation"


@lru_cache(maxsize=1)
def platform():
    exe,_,lib=c.tools()
    return c.identity(exe,lib)


def tier(measurements, mode="schedule"):
    if mode not in ("schedule", "arithmetic"):
        raise ValueError(f"Unsupported fidelity mode: {mode!r}")
    if not measurements or not all(x.get("games", True if mode == "arithmetic" and "paired_screen" in x else False) for x in measurements):
        return "unverified"
    if mode == "schedule":
        if all(x["exact"] and x["screen"] == "byte-matched" for x in measurements):
            return "byte-matched"
        if not all(x["history_ok"] for x in measurements):
            return "history failed"
        for level in ("rejected", "unverified", "experimental", "near"):
            if any(x["screen"] == level for x in measurements):
                return level
        return "unverified"

    if not all(x.get("history_ok", False) for x in measurements):
        return "history failed"
    verdicts = []
    for x in measurements:
        ps = x.get("paired_screen")
        if ps is None and "paired_frames" in x:
            ps = metrics.paired_screen(x["paired_frames"], x.get("history_ok", True))
        if isinstance(ps, dict):
            verdicts.append(ps.get("screen", "unverified"))
        elif isinstance(ps, str):
            verdicts.append(ps)
        else:
            verdicts.append("unverified")
    for level in ("rejected", "history failed", "unverified", "parity-ref", "closer-to-ref"):
        if level in verdicts:
            return level
    return "unverified"


def paired_report(measurements, dataset=None, split="validation"):
    """Build an arithmetic-change paired report against reconstructed FP32 reference with worst case."""
    scenes = []
    all_rows = []
    for idx, x in enumerate(measurements or ()):
        rows = x.get("paired_frames") or []
        ps = x.get("paired_screen")
        if not isinstance(ps, dict):
            ps = metrics.paired_screen(rows, x.get("history_ok", True))
        scenes.append(dict(scene=x.get("scene", idx), **ps))
        for r in rows:
            tagged = dict(r)
            if tagged.get("frame") is None:
                tagged["frame"] = f"{x.get('scene', idx)}#{len(all_rows)}"
            all_rows.append(tagged)
    overall = metrics.paired_screen(all_rows, all(x.get("history_ok", False) for x in (measurements or ())))
    return dict(
        mode="arithmetic",
        policy=metrics.POLICY_VERSION,
        tier=tier(measurements, mode="arithmetic"),
        reference_note=metrics.FP32_REFERENCE_NOTE,
        wins=overall["wins"],
        ties=overall["ties"],
        losses=overall["losses"],
        frames=overall["frames"],
        mean_delta_mae=overall["mean_delta_mae"],
        mean_delta_rms=overall["mean_delta_rms"],
        worst_case=overall["worst_case"],
        screens=scenes,
    )


def fresh(f,w):
    return cliff.control(f"{f}{w}-o{2 if f=='a' and w>=640 else 3}") or cliff.control(f+"-full")


def assess(f,w,home,data,dataset,split="validation",crops=True):
    label=f+str(w)
    ref=c.bundle(f)
    control=q.read(c.CLIFF/("installed-"+f)/"baseline.json")
    sig=key([metrics.METRIC_VERSION,label,control["key"],platform(),q.digest(player.binary()),dataset,split,
             q.digest(home/"context/context.bin"),q.digest(home/"unified_manifest.json"),
             q.digest(Path(player.__file__)),crops,"native-1x",player.MODES])
    root=ROOT/label/sig[:20]
    scenes=[]
    for name,frames in data[split].items():
        d=root/name
        record=d/"numbers.json"
        if not record.exists():
            player.compare(f,w,home,frames,d,scene=name,private_crops=crops,gameplay=True,verify=home==ref)
        r=q.read(record)
        r["screen"]=metrics.screen([a["image"] for a in r["frames"]],
                                   not r["raw_mismatch"],r["exact"])
        scenes.append(r)
    rows=[row for s in scenes for row in s["frames"]]
    def peak(k):
        return max((row["image"].get(k) or 0 for row in rows),default=None)
    report=dict(key=sig,label=label,dataset=dataset,split=split,policy=metrics.POLICY_VERSION,
                mode="schedule",
                limits=metrics.LIMITS,tier=tier(scenes,mode="schedule"),visual="unverified",frames=len(rows),
                scene_names=list(data[split]),screens=[s["screen"] for s in scenes],
                raw=sum(s["raw_mismatch"] for s in scenes),rgb=sum(s["image_mismatch"] for s in scenes),
                max_logit=max(row["maxima"]["logit"] for row in rows),
                max_alpha=max(row["maxima"]["alpha"] for row in rows),
                mae=peak("mae"),temporal=peak("temporal"),relative=peak("relative"),maximum=peak("max"),
                min_psnr=min((r["image"]["psnr"] for r in rows if r["image"]["psnr"]!=None),default=None),
                reference_note=metrics.FP32_REFERENCE_NOTE)
    q.save(root/"decision.json",report)
    return report


def validate_trial(spec,home,data,dataset,runs=20,rounds=4):
    f,w=spec.family,spec.grid
    base=fresh(f,w)
    q.require(base is not None,"Fresh control not ready")
    ctr=assess(f,w,base,data,dataset,crops=False)
    q.require(ctr["tier"]=="byte-matched","Control changed, isolate rebuild before attribution")
    out=home.parent/"validation.json"
    quality=assess(f,w,home,data,dataset)
    timing=cliff.time_set(f,w,{"control":base,"trial":home},runs,rounds)
    arms=timing["arms"]
    paired=[a["median_ms"]-b["median_ms"] for a,b in zip(arms["control"]["samples"],arms["trial"]["samples"])]
    row=dict(quality=quality,timing=timing["key"],control=ctr["key"],paired_savings=paired,
             stock_ms=arms["control"]["median"],median_ms=arms["trial"]["median"],p95_ms=arms["trial"]["p95"],
             diagnostic=quality["tier"]!="byte-matched",deployment=False)
    q.save(out,row)
    print(spec.label,quality["tier"],quality["screens"],round(row["median_ms"],3),
          round(quality["mae"],4),round(quality["max_logit"],6),flush=True)
    return row


def existing(spec):
    k=search.token(spec,platform())
    path=search.TRIALS/k[:20]
    if c.ready(path/"bundle",k):
        return path/"bundle"
    state=path/"trial.json"
    if state.exists() and q.read(state)["status"]=="failed":
        return False
    return None


def run(specs,data,dataset,runs=20,rounds=4,wait=0):
    pending=list(specs)
    stop=time.monotonic()+wait
    errors=[]
    while pending:
        for spec in pending.copy():
            try:
                home=existing(spec)
                if home is None or fresh(spec.family,spec.grid) is None:
                    continue
                pending.remove(spec)
                if home:
                    validate_trial(spec,home,data,dataset,runs,rounds)
            except Exception as err:
                print("validation failed",spec.label,repr(err),flush=True)
                errors.append(spec.label)
                if spec in pending:
                    pending.remove(spec)
        if not pending or time.monotonic()>stop:
            break
        time.sleep(20)
    return pending,errors


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--frames-list",required=True,type=Path)
    p.add_argument("--wait",type=int,default=0)
    args=p.parse_args()
    data=player.split(args.frames_list)
    dataset=player.validate_split(data)
    specs=[t for f in "ba" for t in search.discover(f,384)]
    for f in "ba":
        print("control",f,assess(f,384,fresh(f,384),data,dataset,crops=False)["tier"],flush=True)
    pending,errors=run(specs,data,dataset,wait=args.wait)
    print(len(pending),"pending",errors)
