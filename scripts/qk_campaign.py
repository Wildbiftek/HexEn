"""Bounded, private experiments on retained signed controls. No staging or installation."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shutil
import tempfile

from scripts import fidelity_control as c, gap_graphs as g, gap_replay, v81_profile as vp
from scripts.fidelity_control import q

HOME=vp.HOME/"campaign"


def treatment(height,mode):
    out={}
    for token in mode.split("+"):
        if token=="balanced":
            q.require(height==328,"11 rows require 34 window columns at 328")
            # 11 * 34 = 374. At horizontally padded sites 11 * 35 would exceed the 384 window limit.
            out.update({f"b{i:02}":11 for i in (1,4,66,69)})
            out.update({f"b{i:02}":10 for i in (2,3,67,68)})
        elif token=="shift10":
            q.require(height in (320,328),"Expected shifted groups of seven")
            out.update({f"b{i:02}":10 for i in (2,4,67,69)})
        elif token=="inner10":
            q.require(height==328,"Expected 328-high field")
            out.update({f"b{i:02}":10 for i in (1,2,3,4,66,67,68,69)})
        elif token in ("fold64","fold128","early"):
            q.require("norm" not in out,"One Q/K change at a time")
            out["norm"]=dict.fromkeys(("b00","b70"),token)
        elif token=="entry2exit4":
            q.require(height==256,"A448 only")
            out.update(b00=2,b70=4)
        else:
            raise ValueError("Unknown study "+token)
    return out


def build(height,mode,tools,dry=False):
    base,src=g.source(height)
    plan=treatment(height,mode)
    cfg=q.read(base/"session.json")
    entry,=cfg["graphs"]
    entry["graph"]="graphs/"+entry["name"]
    if dry:
        ns,ts=q.load_graph(src)
        q.apply_plan(ns,ts,plan,src)
        return len(ns)
    exe,env,lib=tools
    meta=dict(source=c.graph_key(src),identity=c.identity(exe,lib),plan=plan,session=cfg,
              code=[q.digest(Path(p)) for p in (__file__,q.__file__,Path(__file__).with_name("npu_norm.py"))])
    token=c.key(meta)
    parent=HOME/str(height)/mode
    folder=parent/token[:20]
    if not c.ready(folder,token):
        parent.mkdir(exist_ok=True,parents=True)
        work=Path(tempfile.mkdtemp(dir=parent,prefix="pending-"))
        trial=work/entry["graph"]
        q.emit_graph(src,trial,plan)
        q.check_plan(src,trial,plan)
        q.save(work/"session.json",cfg)
        q.save(work/"build.json",meta)
        print("Compiling",height,mode,work.name,flush=True)
        receipt=c.compile_context(work,cfg,exe,env,timeout=2400)
        q.save(work/"receipt.json",dict(key=token,session_sha=q.digest(work/"session.json"),**receipt))
        work.rename(folder)
    q.check_plan(src,folder/entry["graph"],plan)
    q.save(parent/"index.json",dict(key=token))
    print("Ready",height,mode,folder.name,flush=True)
    return folder


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("height",type=int,choices=sorted(g.SOURCES))
    ap.add_argument("modes",nargs="+")
    op=ap.add_mutually_exclusive_group()
    op.add_argument("--dry-run",action="store_true")
    op.add_argument("--compile-only",action="store_true")
    ap.add_argument("--jobs",type=int,choices=(1,2,3,4),default=2)
    ap.add_argument("--frames-list",type=Path)
    ap.add_argument("--runs",type=int,default=24)
    ap.add_argument("--rounds",type=int,default=4)
    ap.add_argument("--compare",nargs="*",default=[],help="Existing gap_graphs trials")
    args=ap.parse_args()
    height=args.height
    q.require(len(set(args.modes))==len(args.modes)<=8,"Use at most eight distinct plans")
    for m in args.modes:
        print(m,build(height,m,None,True),"nodes",flush=True)
    if args.dry_run:
        return
    if not args.compile_only:
        q.require(args.frames_list and args.runs>=20 and args.rounds>=4 and args.rounds%2==0,"Use paired validation inputs and four or more even rounds")
    homes={"stock":g.source(height)[0]}
    for m in args.compare:
        q.require(m.isalnum() and m not in homes and m not in args.modes,"Bad comparison label")
        existing=g.path(height,m)
        q.require(existing and q.read(existing/"contract.json")["meta"]["base"]==c.graph_key(g.source(height)[1]),
                  "Missing or incompatible comparison")
        homes[m]=existing
    with c.device():
        tools=c.tools()
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            jobs={m:pool.submit(build,height,m,tools) for m in args.modes}
            for m,job in jobs.items():
                homes[m]=job.result()
    if args.compile_only:
        return
    from scripts.fidelity_player import split,validate_split
    scenes=split(args.frames_list)
    validate_split(scenes)
    frames=[p for v in scenes["validation"].values() for p in v][:4]
    q.require(len(frames)==4,"Need four validation inputs")
    result=gap_replay.compare_contexts(height,homes,frames,args.runs,args.rounds,HOME/"timing")
    for m,row in result["arms"].items():
        print(m,row,flush=True)


if __name__=="__main__":
    main()
