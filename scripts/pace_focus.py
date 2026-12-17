"""Time full and reduced working grids separately for two Preset A center densities."""
import argparse
import os
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time

from scripts import dragonfly_study, gap_playback as playback, fidelity_control as c
from scripts.fidelity_control import q


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--player",type=Path,required=True)
    ap.add_argument("--frames-list",type=Path,default=c.ROOT/"results/npu_main/unique.txt")
    args=ap.parse_args()
    frames=dragonfly_study._validation_frames(args.frames_list)
    exe=args.player.resolve()
    home=c.bundle("a")
    env=c.sdk_htp_environment(c.resolve_runtime_sdk()[0])
    root=c.ROOT/"results/pace-focus"/str(time.time_ns())
    root.mkdir(parents=True)
    print(root.name,flush=True)
    views={f"{w}-{k}":(w,k) for w in (448,512) for k in (w,384,320)}
    records={name:[] for name in views}
    with c.device(),tempfile.TemporaryDirectory(dir=root) as tmp:
        work=Path(tmp)
        for n in range(4):
            jobs=[]
            for label in q.order(list(views),n):
                w,k=views[label]
                jobs.append(dict(name=label,preset=f"1x_{w}",native_mode=True,boost=1.,temporal=.3,
                    reset_temporal_per_frame=False,
                    foveation=dict(enabled=k!=w,single=str(k) if k!=w else "step",width=60,height=60),
                    frames=[dict(in_bgra=str(frames[i%4]),out_bgra=os.devnull) for i in range(32)]))
            q.save(work/"spec.json",dict(jobs=jobs,report_json=str(work/"output.json")))
            with (root/f"{n}.log").open("wb") as log:
                subprocess.run([exe,"--config",home,"--threads","8","--render-batch",work/"spec.json"],
                               cwd=c.ROOT,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=300,env=env)
            rows=q.read(work/"output.json")["jobs"]
            q.require([r["name"] for r in rows]==[j["name"] for j in jobs],"Incomplete matrix")
            for row in rows:
                label=row["name"]
                w,k=views[label]
                q.require(row["working_preset"]==f"1x_{k}" and row["preset"]==f"1x_{w}",
                          "Unexpected sampling layout")
                result=playback.summarize(row["frames"],1,8,24)
                result["center"]=row["protected_center"]
                if records[label]:
                    q.require(records[label][0]["hashes"]==result["hashes"],"Unstable replay")
                records[label].append(result)
            q.save(root/"rounds.json",records)
    for name,rows in records.items():
        print(name,rows[0]["center"],*[round(median(r[phase][t] for r in rows),3)
              for phase in ("qnn","processing") for t in ("median","p95")],flush=True)


if __name__=="__main__":
    main()
