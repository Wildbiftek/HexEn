"""Early 512 -> 640 playback screen before full Preset B verification."""
import argparse
from pathlib import Path
from scripts import dragonfly_verify as verify, gap_validate as v, gap_playback as play
from scripts.fidelity_control import q


def compare(data, exe):
    dataset=v.player.validate_split(data)
    base=v.c.bundle("b")
    homes={"stock":base,"wide":v.locate("b640-wide"),"exit":v.locate("b640-exit")}
    for name,n in [("wide",3),("exit",2)]:
        q.require(len(v.match(base,homes[name]))==n,"Unexpected partition count")
    env=v.c.tools()[1]
    key=v.c.key([dataset,q.digest(exe),*[v.c.fingerprint(p) for p in homes.values()],
                 q.digest(Path(__file__)),q.digest(Path(play.__file__))])
    root=homes["exit"].parent/"early"/key[:20]
    root.mkdir(parents=True,exist_ok=True)
    frames=next(iter(data["validation"].values()))
    preset="2x_512_640"
    rounds=[]
    with v.c.device():
        for i in range(6):
            results={}
            for arm in q.order(list(homes),i):
                results[arm]=play.run(homes[arm],frames,exe,env,root,8,32,False,preset_id=preset)
                print(i,arm,results[arm][preset]["qnn"],flush=True)
            rounds.append(results)
    stats={}
    for arm in ("wide","exit"):
        stats[arm]=play.compare([dict(control=r["stock"],trial=r[arm]) for r in rounds])[preset]
    q.save(root/"early.json",dict(rounds=rounds,stats=stats,key=key))
    print(root.name,stats,flush=True)
    r=stats["exit"]
    return r["wins"]>=5 and r["reduction_pct"]>=1 and r["trial"]["qnn"]["p95"]<=r["control"]["qnn"]["p95"]


if __name__=="__main__":
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--player",type=Path,required=True)
    ap.add_argument("--frames-list",type=Path,default=v.c.ROOT/"results/npu_main/unique.txt")
    args=ap.parse_args()
    data=v.player.split(args.frames_list)
    if compare(data,args.player.resolve()):
        passed=verify.verify(data,args.player.resolve(),mode="b640-exit")
        print("Full verification",passed)
    else:
        print("Exit failed early playback. Keep stock.")
