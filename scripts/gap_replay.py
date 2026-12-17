"""Paired signed execution with real player inputs and every cross-stage edge checked."""
import argparse
from pathlib import Path
from statistics import median
import subprocess
import tempfile
import time

from scripts import fidelity_cliff as cliff, fidelity_player as player, gap_graphs as graphs
from scripts.fidelity_control import q, ROOT, device, tools, identity, key
from scripts.gap_graphs import ROOT as LAB


def binary():
    from scripts.run_universal_overlay import COMPILER,overlay_compile_command
    source=ROOT/"native"/"gap_chain.cpp"
    deps=[source,ROOT/"native"/"teacher_v35_unified_bench.cpp",ROOT/"native"/"quant_ffn.cpp",
          ROOT/"native"/"qnn_ion_shm.hpp",ROOT/"native"/"qnn_dep_check.hpp",ROOT/"native"/"qnn_partition.hpp"]
    home=LAB/"bin"/key([q.digest(p) for p in deps])[:20]
    home.mkdir(exist_ok=True,parents=True)
    exe=home/"gap_chain.exe"
    if not exe.exists():
        subprocess.run(overlay_compile_command(COMPILER,source,exe),check=True,cwd=ROOT)
    return exe


def inputs(height,frames):
    base,src=graphs.source(height)
    w=int(src.name[2:])
    k=key([q.digest(base/"context/context.bin"),q.digest(player.binary()),[q.digest(p) for p in frames],
           q.digest(base/f"weights_g_{w}.bin"),q.digest(base/"unified_manifest.json")])
    folder=LAB/"inputs"/k[:20]
    folder.mkdir(exist_ok=True,parents=True)
    record=folder/"record.json"
    if record.exists():
        r=q.read(record)
        if r["key"]==k and all((folder/n).is_file() and q.digest(folder/n)==v for n,v in r["files"].items()):
            return folder,r
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        work=Path(tmp)
        player.execute(work,base,w,frames,("reset",))
        rows=[]
        hashes=[]
        for i in range(len(frames)):
            name=f"{i}.input"
            (work/f"reset-{i}.input").replace(folder/name)
            rows.append(name)
            hashes.append(q.digest(work/f"reset-{i}.raw"))
    files={n:q.digest(folder/n) for n in rows}
    q.require(len(set(files.values()))==len(rows),"Repeated player inputs")
    q.save(folder/"io.json",dict(frames=rows))
    files["io.json"]=q.digest(folder/"io.json")
    r=dict(key=k,files=files,raw=hashes)
    q.save(record,r)
    return folder,r


def summary(samples,expected):
    times=[r["total"]["median"] for r in samples]
    return dict(median=median(times),p95=median(r["total"]["p95"] for r in samples),
                bounds=[min(times),max(times)],exact=all(r["hashes"]==expected for r in samples),
                stages=[median(r["stages"][n]["median"] for r in samples) for n in sorted(samples[0]["stages"],key=lambda n:int(n[4:]) if n.startswith("part") else 0)],
                transfer=median(r["transfer"]["median"] for r in samples),bytes=samples[0]["handoff_bytes"])


def run(height,modes,frames,calls=12,rounds=2):
    source,_=graphs.source(height)
    homes={"stock":source}
    for m in modes:
        if m=="stock":
            continue
        h=graphs.path(height,m.removesuffix("-copy"))
        q.require(h is not None,"Missing "+m)
        contract=q.read(h/"contract.json")
        q.require(contract["meta"]["base"]==graphs.c.graph_key(graphs.source(height)[1]),"Stale parent")
        homes[m]=h
    return compare_contexts(height,homes,frames,calls,rounds,LAB/"timing")


def compare_contexts(height,homes,frames,calls,rounds,destination):
    """Time whole contexts or chains using an explicit local control."""
    q.require(rounds>=2 and rounds%2==0 and 4<=calls<=1000,"Need even paired rounds")
    exe=binary()
    _,env,lib=tools()
    folder,refs=inputs(height,frames)
    meta=dict(calls=calls,rounds=rounds,height=height,inputs=refs,identity=identity(exe,lib),
              contexts={m:q.read(d/"receipt.json")["binary_sha"] for m,d in homes.items()})
    k=key(meta)
    root=destination/k[:20]
    root.mkdir(exist_ok=True,parents=True)
    out=root/"results.json"
    if out.exists():
        r=q.read(out)
        if r["key"]==k:
            return r
    data={name:[] for name in homes}
    for i in range(rounds):
        with device():
            for m in q.order(list(homes),i):
                output=root/f"{i}-{m}.json"
                with output.with_suffix(".log").open("w") as stream:
                    subprocess.run([exe,homes[m],folder/"io.json",str(calls),str(int(m.endswith("-copy"))),output],
                                   env=env,cwd=ROOT,stdout=stream,stderr=subprocess.STDOUT,timeout=300,check=True)
                r=q.read(output)
                q.require(len(r["times"])==calls and len(r["hashes"])==len(frames),"Truncated execution")
                data[m].append(r)
                print(height,i,m,round(r["total"]["median"],3),r["hashes"]==refs["raw"],flush=True)
    arms={name:summary(rows,refs["raw"]) for name,rows in data.items()}
    result=dict(key=k,meta=meta,arms=arms,samples=data)
    q.require(arms["stock"]["exact"],"Replay differs from the player")
    q.save(out,result)
    return result


def inputs_for_control(control_label,frames):
    """Extract deterministic player-lifted inputs and raw U16 hashes for any Preset A or B control."""
    base=cliff.control(control_label)
    q.require(base is not None,"Missing control "+control_label)
    spec,=q.read(base/"session.json")["graphs"]
    w=int(spec["name"][2:])
    k=key([control_label,q.digest(base/"context/context.bin"),q.digest(player.binary()),[q.digest(p) for p in frames],
           q.digest(base/f"weights_g_{w}.bin"),q.digest(base/"unified_manifest.json")])
    folder=LAB/"inputs"/control_label/k[:20]
    folder.mkdir(exist_ok=True,parents=True)
    record=folder/"record.json"
    if record.exists():
        r=q.read(record)
        if r["key"]==k and all((folder/n).is_file() and q.digest(folder/n)==v for n,v in r["files"].items()):
            return folder,r
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        work=Path(tmp)
        player.execute(work,base,w,frames,("reset",))
        rows=[]
        hashes=[]
        for i in range(len(frames)):
            name=f"{i}.input"
            (work/f"reset-{i}.input").replace(folder/name)
            rows.append(name)
            hashes.append(q.digest(work/f"reset-{i}.raw"))
    files={n:q.digest(folder/n) for n in rows}
    q.require(len(set(files.values()))==len(rows),"Repeated player inputs")
    q.save(folder/"io.json",dict(frames=rows))
    files["io.json"]=q.digest(folder/"io.json")
    r=dict(key=k,control=control_label,files=files,raw=hashes)
    q.save(record,r)
    return folder,r


def compare_for_control(control_label,homes,frames,calls,rounds,destination):
    """Paired alternating gap_chain.exe timing + exact U16 parity for any Preset A or Preset B control."""
    q.require(rounds>=2 and rounds%2==0 and 4<=calls<=1000,"Need even paired rounds")
    exe=binary()
    _,env,lib=tools()
    folder,refs=inputs_for_control(control_label,frames)
    meta=dict(calls=calls,rounds=rounds,control=control_label,inputs=refs,identity=identity(exe,lib),
              contexts={m:q.read(d/"receipt.json")["binary_sha"] for m,d in homes.items()})
    k=key(meta)
    root=destination/k[:20]
    root.mkdir(exist_ok=True,parents=True)
    out=root/"results.json"
    if out.exists():
        r=q.read(out)
        if r["key"]==k:
            return r
    data={name:[] for name in homes}
    for i in range(rounds):
        with device():
            for m in q.order(list(homes),i):
                output=root/f"{i}-{m}.json"
                with output.with_suffix(".log").open("w") as stream:
                    subprocess.run([exe,homes[m],folder/"io.json",str(calls),str(int(m.endswith("-copy"))),output],
                                   env=env,cwd=ROOT,stdout=stream,stderr=subprocess.STDOUT,timeout=300,check=True)
                r=q.read(output)
                q.require(len(r["times"])==calls and len(r["hashes"])==len(frames),"Truncated execution")
                data[m].append(r)
                print(control_label,i,m,round(r["total"]["median"],3),r["hashes"]==refs["raw"],flush=True)
    arms={name:summary(rows,refs["raw"]) for name,rows in data.items()}
    result=dict(key=k,meta=meta,arms=arms,samples=data)
    q.require(arms["stock"]["exact"],"Replay differs from the player")
    q.save(out,result)
    return result


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--frames-list",type=Path,required=True)
    p.add_argument("--heights",nargs="+",type=int,default=[312,328,360])
    p.add_argument("--control",type=str,default=None,help="Optional Preset A/B control label (e.g. b512-o3, b640-o3, a448-o3)")
    p.add_argument("--arm",action="append",default=[],help="Candidate arm name=path for --control mode")
    p.add_argument("--modes",nargs="+",default=["stages","halves"])
    p.add_argument("--calls",type=int,default=12)
    p.add_argument("--rounds",type=int,default=2)
    p.add_argument("--wait",type=int,default=0)
    a=p.parse_args()
    data=player.split(a.frames_list)
    player.validate_split(data)
    frames=next(iter(data["validation"].values()))
    if a.control:
        base=cliff.control(a.control)
        q.require(base is not None,"Missing control "+a.control)
        homes={"stock":base}
        for spec in a.arm:
            q.require("=" in spec,"Expected --arm name=path")
            name,raw_path=spec.split("=",1)
            homes[name]=Path(raw_path).resolve()
        compare_for_control(a.control,homes,frames,a.calls,a.rounds,LAB/"timing"/a.control)
        return
    start=time.monotonic()
    pending=a.heights.copy()
    while pending:
        for h in pending.copy():
            if any(m!="stock" and not (LAB/f"{h}-{m.removesuffix('-copy')}"/"index.json").exists() for m in a.modes):
                continue
            run(h,a.modes,frames,a.calls,a.rounds)
            pending.remove(h)
        if pending:
            q.require(time.monotonic()-start<a.wait,"Unfinished heights "+str(pending))
            time.sleep(15)


if __name__=="__main__":
    main()
