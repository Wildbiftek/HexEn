"""Full-ladder validation for an optional A640 partition. Keeps the installed models read-only."""
from pathlib import Path
from statistics import median
import argparse
import shutil
import subprocess
import tempfile
import time

from scripts import gap_graphs as g, gap_replay as replay, fidelity_control as c
from scripts import fidelity_cliff as cliff, fidelity_validate as val, fidelity_player as player
from scripts.run_universal_overlay import build_overlay
from scripts.fidelity_control import q


def locate(mode):
    parent=g.ROOT/"ladders"/mode
    k=q.read(parent/"index.json")["key"]
    home=parent/k[:20]
    q.require(c.ready(home,k),"Missing or stale ladder")
    return home


def match(base,trial):
    original=q.read(base/"unified_manifest.json")
    changed=q.read(trial/"unified_manifest.json")
    q.require(original["presets"]==changed["presets"] and len(changed["presets"])==12,
              "Incomplete preset matrix")
    left=original["graphs"]
    right=changed["graphs"]
    q.require(len(left)==len(right)==5,"Missing grid")
    for a,b in zip(left,right):
        for attr in ("name","valid","field","in_scale","out_scale","in_zp","out_zp","weights_file"):
            q.require(a[attr]==b[attr],"Modified external tensor metadata")
        q.require(q.digest(base/a["weights_file"])==q.digest(trial/b["weights_file"]),"Changed lift")
        if a["name"]!="g_640":
            q.require(a==b and c.graph_key(base/"graphs"/a["name"])==c.graph_key(trial/"graphs"/a["name"]),
                      "Unrelated change")
    slot,=[s for s in right if s["name"]=="g_640"]
    parts=slot["partition_graphs"]
    data=q.read(trial/"compile.json")
    q.require([row["name"] for row in data["graphs"]]==[row["name"] for row in left[:-1]]+parts,
              "Unexpected compile order")
    for name in parts:
        flags=data["compiled_htp"][name]
        q.require(flags["optimization_level"] in (2,3) and flags["dlbc"] and flags["hvx_threads"]==8,
                  "Unexpected physical options")
    return parts


def raw_view(home,work,names):
    cfg=q.read(home/"session.json")
    cfg["graphs"]=[row for row in cfg["graphs"] if row["name"] in names]
    q.require([s["name"] for s in cfg["graphs"]]==names,"Wrong physical chain")
    cfg["bench_chains"]=[]
    for row in cfg["graphs"]:
        row["graph"]=str(home/"graphs"/row["name"])
    (work/"context").mkdir(parents=True)
    q.save(work/"session.json",cfg)
    shutil.copyfile(home/"context/context.bin",work/"context/context.bin")


def gate(arms,budget,used):
    a,b=arms["control"],arms["trial"]
    wins=sum(y["total"]["median"]<x["total"]["median"] for x,y in zip(a,b))
    q.require(len(a)==len(b) and len(a)>=4 and not len(a)%2,"Need matched paired rounds")
    stats={k:{t:median(x["total"][t] for x in values) for t in ("median","p95")} for k,values in arms.items()}
    saving=100*(1-stats["trial"]["median"]/stats["control"]["median"])
    reasons=[]
    if used>budget:
        reasons.append("higher spill allocation")
    if wins*4<3*len(a) or saving<1:
        reasons.append("inconsistent or under 1% improvement")
    if stats["trial"]["p95"]>stats["control"]["p95"]:
        reasons.append("worse p95")
    return dict(wins=wins,rounds=len(a),speedup_pct=saving,stats=stats,stock_spill=budget,
                partition_spill=used,rejected=reasons)


def paired(base,trial,parts,frames,root,run_count=24,rounds=4,*,player_inputs=None):
    exe=replay.binary()
    env=c.tools()[1]
    inputs,ref=player_inputs if player_inputs is not None else replay.inputs(360,frames)
    homes={"control":base,"trial":trial}
    samples={k:[] for k in homes}
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        work=Path(tmp)
        for k,h in homes.items():
            raw_view(h,work/k,parts if k=="trial" else ["g_640"])
        with c.device():
            for i in range(rounds):
                for k in q.order(list(homes),i):
                    out=work/f"{k}-{i}.json"
                    subprocess.run([exe,work/k,inputs/"io.json",str(run_count),"0",out],
                                   check=True,timeout=240,cwd=c.ROOT,env=env)
                    row=q.read(out)
                    q.require(row["hashes"]==ref["raw"],"Raw player outputs changed")
                    samples[k].append(row)
                    print(i,k,round(row["total"]["median"],3),flush=True)
    budget=q.read(base/"compile.json")["compiled_htp"]["g_640"]["spill_fill_buffer_bytes"]
    htp=q.read(trial/"compile.json")["compiled_htp"]
    spill=sum(htp[n]["spill_fill_buffer_bytes"] for n in parts)
    return dict(**gate(samples,budget,spill),samples=samples,inputs=ref)


def batch(folder,frames,exe,env,root,focus=False):
    # Native rendered frames with history, including 2x and a model switch
    # between grid sizes. Reuse output filenames, hash before removing.
    presets=q.read(folder/"unified_manifest.json")["presets"]
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        work=Path(tmp)
        jobs=[]
        for row in presets:
            pid=row["id"]
            if focus and "640" not in pid:
                continue
            pairs=[dict(in_bgra=str(path),out_bgra=str(work/f"{pid}-{i}.bgra")) for i,path in enumerate(frames)]
            jobs.append(dict(name=pid,preset=pid,native_mode=True,boost=1.,temporal=.30,
                             temporal_reprojection=True,reset_temporal_per_frame=False,frames=pairs))
        q.save(work/"jobs.json",dict(jobs=jobs,report_json=str(work/"report.json")))
        with c.device(),(root/"overlay.log").open("w") as log:
            subprocess.run([exe,"--config",folder,"--threads","8","--render-batch",work/"jobs.json"],
                           check=True,timeout=600,env=env,cwd=c.ROOT,stdout=log,stderr=subprocess.STDOUT)
        observed=q.read(work/"report.json")["jobs"]
        q.require([r["preset"] for r in observed]==[r["preset"] for r in jobs],"Preset substitution")
        result={}
        for job in observed:
            pid=job["name"]
            hashes=[]
            for i in range(len(frames)):
                p=work/f"{pid}-{i}.bgra"
                q.require(p.stat().st_size==2880*1800*4,"Truncated render")
                hashes.append(q.digest(p))
            result[pid]=dict(hashes=hashes,ms=[r["qnn_ms"] for r in job["frames"]])
        return result


def verify(mode,data):
    dataset=player.validate_split(data)
    trial=locate(mode)
    base=cliff.control("a-full")
    parts=match(base,trial)
    root=trial.parent/"reports"
    root.mkdir(exist_ok=True)
    exe=build_overlay()
    env=c.tools()[1]
    key=c.key([dataset,q.digest(exe),q.digest(player.binary()),q.digest(replay.binary()),
               c.fingerprint(trial),c.fingerprint(base),val.platform(),q.digest(Path(__file__))])
    result=dict(key=key,mode=mode,parts=parts,dataset=dataset,checks={},matrix={},verified=False)
    report=root/f"{key[:20]}.json"
    frames=next(iter(data["validation"].values()))
    result["timing"]=paired(base,trial,parts,frames,root)
    q.save(report,result)
    for w in c.WIDTHS:
        chk=val.assess("a",w,trial,data,dataset,crops=False)
        result["checks"][str(w)]=chk
        q.require(chk["tier"]=="byte-matched","Player history mismatch")
        print("Player parity",w,flush=True)
        q.save(report,result)
    for split in ("validation","final"):
        for scene,seq in data[split].items():
            control=batch(base,seq,exe,env,root,split=="final")
            candidate=batch(trial,seq,exe,env,root,split=="final")
            q.require(all(candidate[k]["hashes"]==v["hashes"] for k,v in control.items()),"Render mismatch")
            result["matrix"][split+"-"+scene]=dict(control=control,trial=candidate)
            print("Display parity",split,len(control)*len(seq),flush=True)
            q.save(report,result)
    result["locked"]=val.assess("a",640,trial,data,dataset,split="final",crops=False)
    q.require(result["locked"]["tier"]=="byte-matched","Locked history mismatch")
    result["verified"]=not result["timing"]["rejected"]
    q.save(report,result)
    q.save(trial.parent/"verification.json",result)
    print("Verified",result["verified"],trial.name,result["timing"]["stats"],flush=True)


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("mode")
    p.add_argument("--frames-list",type=Path,required=True)
    p.add_argument("--wait",type=int,default=0)
    a=p.parse_args()
    start=time.monotonic()
    while not (g.ROOT/"ladders"/a.mode/"index.json").is_file() and time.monotonic()-start<a.wait:
        time.sleep(30)
    verify(a.mode,player.split(a.frames_list))
