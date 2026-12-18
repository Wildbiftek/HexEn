"""Materialize a private full ladder with one selected, exactly partitioned 640 graph."""
import argparse
from pathlib import Path
import shutil
import tempfile

from scripts import fidelity_control as c, fidelity_cliff as cliff, gap_graphs as g
from scripts.fidelity_control import q


B640_CUTS = {"b640-wide": ["b00_end","b29_end","b30_end"], "b640-exit": ["b29_end","b30_end"]}


def spill(home):
    rows=q.read(home/"compile.json")["compiled_htp"]
    return sum(r["spill_fill_buffer_bytes"] for r in rows.values())


def transfer(src,dst):
    """Relocate stage weights into the same trial, with no references to other bundles."""
    dst.mkdir(parents=True)
    ns,ts=q.load_graph(src)
    for row in ts:
        if row[-1]=="-":
            continue
        path=(src/row[-1]).resolve(strict=True)
        q.require(path.is_relative_to(c.ROOT.resolve()),"Out-of-tree source")
        q.require(row[1]=="3" and path.parent.name=="weights","Unexpected non-weight file")
        row[-1]="weights/"+path.name
        (dst/"weights").mkdir(exist_ok=True)
        out=dst/row[-1]
        if out.exists():
            q.require(q.digest(out)==q.digest(path),"Weight name collision")
        else:
            shutil.copyfile(path,out)
    for name in ("graph.json","axis_scales.json"):
        shutil.copyfile(src/name,dst/name)
    (dst/"tensors.txt").write_text("".join(" ".join(t)+"\n" for t in ts),encoding="utf8")
    q.require(c.graph_key(dst)==c.graph_key(src) or all(
        q.digest(src/a[-1])==q.digest(dst/b[-1]) for a,b in zip(q.load_graph(src)[1],ts) if a[1]=="3"),
        "Relocated data changed")


def prepare(base,source,d,mode,replacements=None):
    cfg=q.read(base/"session.json")
    meta=q.read(base/"unified_manifest.json")
    slot,=[i for i in meta["graphs"] if i["name"]=="g_640"]
    part_cfg=q.read(source/"session.json")
    names=[x["name"] for x in part_cfg["graphs"]]
    contract=q.read(source/"contract.json")
    q.require(contract["meta"]["base"]==c.graph_key(base/"graphs/g_640"),"Unmatched source")
    q.require(len(names)>1 and cfg["graph_options"]==part_cfg["graph_options"],"Invalid partition profile")
    armed,=[i for i in cfg["graphs"] if i["name"]=="g_640"]
    stages_meta=contract.get("stages",{})
    preset_b = meta["preset"] == "preset-b"
    if preset_b:
        ends = B640_CUTS.get(mode, [])
        q.require(ends and contract["meta"]["mode"]==mode[5:] and
                  contract["meta"]["target"]=="b640" and names==[f"part{i}" for i in range(len(ends))] and
                  [stages_meta[n]["last"] for n in names]==ends,
                  "Unexpected Preset B cut")
    for item in part_cfg["graphs"]:
        opts=item.get("graph_options",{})
        stage_nodes=stages_meta.get(item["name"],{}).get("nodes",0)
        q.require(opts.get("dlbc")==armed["graph_options"].get("dlbc") and opts.get("opt_level") in (2,3),
                  "Changed compiler flags")
        if preset_b:
            q.require(opts==armed["graph_options"] and opts["opt_level"]==3 and 0<stage_nodes<8000,
                      "Expected B640 O3 with the original flags")
        elif stage_nodes>=2500:
            q.require(opts.get("opt_level")==2,"Oversized partition stage must stay at O=2")
    slot.pop("partition_plan", None)
    slot.update(partition_graphs=names,schedule="partition-"+mode,
                nodes=sum(s["nodes"] for s in contract["stages"].values()))
    d.mkdir(parents=True)
    for row in meta["graphs"]:
        name=row["name"]
        if replacements and name in replacements:
            whole=replacements[name]
            contract_o3=q.read(whole/"contract.json")
            desc=contract_o3["meta"]
            q.require(name in ("g_448","g_512") and not desc["cuts"] and
                      desc["base"]==c.graph_key(base/"graphs"/name) and
                      q.read(whole/"session.json")["graphs"]==[s for s in cfg["graphs"] if s["name"]==name],
                      "Unmatched O3 grid")
            row.update(nodes=contract_o3["stages"][name]["nodes"],schedule=desc["mode"])
            transfer(whole/"graphs"/name,d/"graphs"/name)
        elif name!="g_640":
            shutil.copytree(base/"graphs"/name,d/"graphs"/name)
        shutil.copyfile(base/row["weights_file"],d/row["weights_file"])
    shutil.copyfile(base/"cpu_front_back_weights.bin",d/"cpu_front_back_weights.bin")
    for name in names:
        transfer(source/"graphs"/name,d/"graphs"/name)
    cfg["graphs"]=[i for row in cfg["graphs"] for i in (part_cfg["graphs"] if row is armed else [row])]
    q.save(d/"session.json",cfg)
    q.save(d/"unified_manifest.json",meta)
    q.save(d/"contract.json",contract)
    return cfg


def build(mode,replacements=None,source_dir=None):
    q.require(mode and mode.replace("_","").replace("-","").isalnum(), "Invalid ladder name")
    q.require(mode not in B640_CUTS or source_dir is not None, "Missing B640 source")
    base=c.bundle("b") if mode in B640_CUTS else cliff.control("a-full")
    source=Path(source_dir) if source_dir else g.path(360,mode)
    q.require(base and source,"Need a full stock control and isolated candidate")
    if mode in B640_CUTS:
        info=q.read(source/"contract.json")["meta"]
        q.require(c.ready(source,c.key(info)) and info["mode"]==mode[5:] and info["target"]=="b640",
                  "Expected a verified B640 boundary candidate")
    budget=q.read(base/"compile.json")["compiled_htp"]["g_640"]["spill_fill_buffer_bytes"]
    q.require(spill(source)<=budget,"Sum of partition spill allocations exceeds stock")
    exe,env,lib=c.tools()
    changes={name:q.read(folder/"receipt.json") for name,folder in (replacements or {}).items()}
    k=c.key([c.fingerprint(base),q.read(source/"receipt.json"),q.digest(Path(__file__)),c.identity(exe,lib),changes])
    parent=g.ROOT/"ladders"/mode if not changes else g.ROOT/"realtime"/"combined"/mode
    parent.mkdir(exist_ok=True,parents=True)
    d=parent/k[:20]
    if not c.ready(d,k):
        with tempfile.TemporaryDirectory(dir=parent) as tmp:
            folder=Path(tmp)/"trial"
            cfg=prepare(base,source,folder,mode,replacements)
            print("Building in production order",mode,flush=True)
            try:
                receipt=c.compile_context(folder,cfg,exe,env)
            except Exception:
                shutil.copyfile(folder/"compile.log",parent/"error.log")
                raise
            q.save(folder/"receipt.json",dict(key=k,session_sha=q.digest(folder/"session.json"),**receipt))
            if d.exists():
                d.rename(parent/f"invalid-{c.time.time_ns()}")
            folder.rename(d)
    q.save(parent/"index.json",dict(key=k))
    return d


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("mode")
    p.add_argument("--source-dir",type=Path,help="Isolated B640 partition candidate under the private results tree")
    args=p.parse_args()
    if args.mode in B640_CUTS:
        if not args.source_dir or not args.source_dir.resolve().is_relative_to(c.HOME.resolve()):
            p.error("B640 requires its private --source-dir")
        args.source_dir=args.source_dir.resolve()
    elif args.source_dir:
        p.error("--source-dir is reserved for B640")
    with c.device():
        print(build(args.mode,source_dir=args.source_dir).name)
