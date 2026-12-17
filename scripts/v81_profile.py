"""Private compiler diagnostics. Use the signed runtime, never install artifacts."""
import argparse
from collections import Counter
import csv
import json
import math
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from scripts import fidelity_control as control
from scripts.fidelity_control import ROOT, q, key

HOME = control.HOME / "compiler-profile"
SCHEMA = 1
TRACE_FEATURES = ("enable_input_output_flow_events", "enable_sequencer_flow_events",
                  "htp_json", "runtrace", "memory_info", "traceback", "qhas_schema", "qhas_json")


def sdk():
    from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
    lib, _ = resolve_runtime_sdk()
    q.require(lib and lib.name == "aarch64-windows-msvc", "Need the ARM64 QAIRT SDK")
    lib = lib.resolve()
    tools = lib.parents[1]/"bin"/lib.name
    env = sdk_htp_environment(lib)
    env["PATH"] = str(lib)+os.pathsep+env["PATH"]
    return tools, lib, env


def call(cmd, cwd, env, tag, timeout=300):
    with (cwd/(tag+".log")).open("wb") as log:
        result = subprocess.run(cmd, cwd=cwd, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
    q.require(result.returncode == 0, f"{tag} exited {result.returncode}, see {cwd.name}/{tag}.log")


def trace_compiler(lib, env):
    from scripts.run_universal_overlay import COMPILER, overlay_compile_command
    src = ROOT/"native"/"teacher_v35_unified_bench.cpp"
    deps = [src, src.with_name("qnn_dep_check.hpp"), src.with_name("qnn_ion_shm.hpp"),
            src.parent/"third_party/json.hpp", lib/"QnnHtp.dll", COMPILER]
    token = key([SCHEMA, *map(q.digest, deps)])
    folder = HOME/"bin"/token[:20]
    folder.mkdir(exist_ok=True, parents=True)
    exe = folder/"trace_compiler.exe"
    if not exe.exists():
        with tempfile.TemporaryDirectory(dir=folder) as td:
            tmp = Path(td)/exe.name
            cmd = overlay_compile_command(COMPILER,src,tmp)
            cmd[1:1] = ["-DHEXEN_DIAGNOSTIC_OPTRACE", "-I"+str(lib.parents[1]/"include/QNN")]
            call(cmd,folder,env,"build")
            tmp.replace(exe)
    return exe


def source_graph(bundle):
    cfg = q.read(bundle/"session.json")
    q.require(len(cfg["graphs"]) == 1, "Use an isolated one-graph control")
    entry = cfg["graphs"][0]
    src = (bundle/entry["graph"]).resolve()
    if not (src/"graph.json").is_file():
        src = (ROOT/entry["graph"]).resolve()
    q.require((src/"graph.json").is_file() and
              (src.is_relative_to(bundle.resolve()) or src.is_relative_to(ROOT)),
              "Missing private graph")
    return cfg, src


def trace_context(bundle):
    cfg, src = source_graph(bundle)
    _, lib, env = sdk()
    exe = trace_compiler(lib, env)
    spec = cfg["graphs"][0]
    opts = dict(cfg["graph_options"], **spec.get("graph_options",{}))
    q.require(opts["opt_level"] in (2,3), "Unrecognized optimization level")
    if cfg["preset"] == "preset-a" and int(q.load_graph(src)[1][0][9]) >= 640:
        q.require(opts["opt_level"] == 2, "A640 requires O2")
    token = key([SCHEMA, control.identity(exe,lib), cfg, control.graph_key(src)])
    folder = HOME/"schematics"/token[:20]
    receipt = folder/"trace.json"
    if receipt.exists():
        cache = q.read(receipt)
        q.require(cache["key"]==token and all(q.digest(folder/n)==h for n,h in cache["files"].items()),
                  "Diagnostic cache mismatch")
        return folder
    folder.parent.mkdir(parents=True,exist_ok=True)
    q.require(shutil.disk_usage(folder.parent).free > 8*2**30,"Need 8 GiB free for diagnostics")
    work = Path(tempfile.mkdtemp(prefix="build-",dir=folder.parent))
    spec["graph"] = str(src)
    q.save(work/"session.json",cfg)
    print("Finalize diagnostic",src.name,work.name,flush=True)
    call([exe,work,"--compile-multi"],work,env,"finalize",1800)
    schematic, = work.glob("*schematic*.bin")
    q.require(schematic.stat().st_size>0,"Empty schematic")
    files = ["session.json","compile.json","context/context.bin",schematic.name]
    q.save(work/"trace.json",dict(key=token,files={n:q.digest(work/n) for n in files}))
    work.rename(folder)
    print("Schematic",schematic.name,(folder/schematic.name).stat().st_size,flush=True)
    return folder

def parse_events(path, nodes):
    """Return attributed work, never elapsed-time fractions. Reject partial and ambiguous runs."""
    types = {n["name"]:n["type"] for n in nodes}
    q.require(len(types)==len(nodes) and types, "Ambiguous source names")
    by_site, ops, blocks = {}, Counter(), Counter()
    roots, records, missing = {}, [], []
    with path.open(encoding="utf-8-sig",newline="") as f:
        for row in csv.reader(f):
            if len(row)<7 or row[1]!="EXECUTE" or row[4]!="BACKEND":
                continue
            unit, level, label = row[3],row[5],row[6]
            if level=="ROOT":
                if unit in ("US","CYCLES"):
                    q.require(label not in roots, "Multiple executions in diagnostic log")
                    roots[label]=(unit,int(row[2]))
                continue
            if level!="SUB-EVENT" or unit!="CYCLES":
                continue
            cycles=int(row[2])
            q.require(cycles>=0,"Negative counter")
            name=label.rsplit(":OpId_",1)[0]
            op=types.get(name)
            records.append(dict(label=label,source=name if op else None,op=op,cycles=cycles))
            if not op:
                missing.append(label)
                continue
            q.require(name not in by_site,"Ambiguous node attribution")
            by_site[name]=cycles
            ops[op]+=cycles
            blocks[name.split("_")[0]]+=cycles
    root="Accelerator (execute) time (cycles)"
    unit,total=roots.get(root,("",0))
    covered=sum(r["cycles"] for r in records)
    complete=(unit=="CYCLES" and total>0 and covered==total and len(by_site)==len(types)
              and any(by_site.values()))
    return dict(usable=complete,total_cycles=total if unit=="CYCLES" and total else None,
                subevent_sum=covered,matched=len(by_site),source_count=len(nodes),
                positive=sum(v>0 for v in by_site.values()),unmatched=missing,
                missing=sorted(types.keys()-by_site.keys()),roots=roots,events=records,
                operator_cycles=dict(ops) if complete else None,block_cycles=dict(blocks) if complete else None,
                # A zero assignment does not prove a free or eliminated operation.
                site_cycles={n:v or None for n,v in by_site.items()} if complete else None)


def metadata(tools, env, ctx, work):
    path=work/"metadata.json"
    call([tools/"qnn-context-binary-utility.exe","--context_binary",ctx,"--json_file",path],
         work,env,"inspect")
    graph,=q.read(path)["info"]["graphs"]
    info=graph["info"]
    return dict(name=info["graphName"],blob=info["graphBlobInfo"]["info"],
                extra=info.get("graphBlobInfoV2"),inputs=info["graphInputs"],outputs=info["graphOutputs"])


def profile(bundle, *, trace=False, refresh=False, input_path=None):
    """Caller holds the device lock. Compare one synthetic or supplied lifted input under each mode."""
    tools,lib,env=sdk()
    cfg,src=source_graph(bundle)
    graph=cfg["graphs"][0]["name"]
    nodes,tensors=q.load_graph(src)
    inp,=[t for t in tensors if t[1]=="1"]
    out,=[t for t in tensors if t[1]=="2"]
    q.require(inp[2]==out[2]=="16" and inp[3]==out[3]=="0","Require native U16 input/output")
    input_bytes=math.prod(map(int,inp[7:-1]))*2
    data=input_path.read_bytes() if input_path else (bytes(range(256))*((input_bytes+255)//256))[:input_bytes]
    q.require(len(data)==input_bytes,"Wrong native input length")
    clean=bundle/"context/context.bin"
    diag=trace_context(bundle) if trace else None
    import hashlib
    deps=[tools/"qnn-net-run.exe",tools/"qnn-context-binary-utility.exe",tools/"qnn-profile-viewer.exe",
          lib/"QnnHtp.dll",lib/"QnnSystem.dll",lib/"QnnHtpV81Stub.dll",lib.parent/"hexagon-v81/unsigned/libQnnHtpV81Skel.so"]
    if trace:
        deps.append(lib/"QnnHtpOptraceProfilingReader.dll")
    descriptor=dict(schema=SCHEMA,session=cfg,source=control.graph_key(src),binary=q.digest(clean),
                    diagnostic=q.digest(diag/"trace.json") if diag else None,
                    input=hashlib.sha256(data).hexdigest(),
                    sdk=control.identity(deps[0],lib),tools={p.name:q.digest(p) for p in deps},
                    parser=q.digest(Path(__file__)))
    token=key(descriptor)
    parent=HOME/"runs"/token[:20]
    parent.mkdir(parents=True,exist_ok=True)
    index=parent/"index.json"
    if not refresh and index.is_file():
        record=q.read(index)
        folder=parent/record["folder"]
        q.require(folder.resolve().parent==parent.resolve() and record["key"]==token,"Cache identity error")
        if q.digest(folder/"report.json")==record["sha"]:
            report=q.read(folder/"report.json")
            if report["key"]==token and all((folder/n).is_file() and q.digest(folder/n)==v for n,v in report["files"].items()):
                return folder,report
    work=Path(tempfile.mkdtemp(prefix="run-",dir=parent))
    print("Profile",graph,work,flush=True)
    q.save(work/"identity.json",descriptor)
    files={}
    matches=[]
    raw=work/"input.raw"
    raw.write_bytes(data)
    listing=work/"inputs.txt"
    listing.write_text(str(raw)+"\n",encoding="utf8")
    for mode in (["basic","detailed","optrace"] if trace else ["basic","detailed"]):
        sub=work/mode
        sub.mkdir()
        ctx=diag/"context/context.bin" if mode=="optrace" else clean
        if mode!="detailed":
            meta=metadata(tools,env,ctx,sub)
            q.require(meta["name"]==graph,"Context graph name mismatch")
            if mode=="basic":
                baseline=meta
            else:
                q.require(all(meta[k]==baseline[k] for k in ("inputs","outputs")),"Trace changed graph interface")
        cmd=[tools/"qnn-net-run.exe","--backend",lib/"QnnHtp.dll","--retrieve_context",ctx,
             "--input_list",listing,"--use_native_input_files","--use_native_output_files",
             "--num_inferences","1","--output_dir",sub/"output","--profiling_level",
             "basic" if mode=="basic" else "detailed"]
        if mode=="optrace":
            cmd+=["--profiling_option","optrace"]
        call(cmd,sub,env,"runner")
        result,=(sub/"output").rglob("*.raw")
        q.require(result.stat().st_size==math.prod(map(int,out[7:-1]))*2,"Truncated graph output")
        matches.append(q.digest(result))
        q.require(matches[-1]==matches[0],"Instrumentation changed raw output")
        log=sub/"output/qnn-profiling-data.log"
        files[str(log.relative_to(work))]=q.digest(log)
        viewer=[tools/"qnn-profile-viewer.exe","--input_log",log]
        if mode=="optrace":
            schematic,=diag.glob("*schematic*.bin")
            q.save(sub/"config.json",{"features":dict.fromkeys(TRACE_FEATURES,True)})
            call(viewer+["--reader",deps[-1],"--schematic",schematic,"--output",sub/"decoded.json",
                         "--config",sub/"config.json"],sub,env,"viewer",1200)
            for name in ("decoded.json","decoded_htp.json","decoded_qnn_htp_analysis_summary.json"):
                q.require((sub/name).stat().st_size>100,"Empty trace")
                files[mode+"/"+name]=q.digest(sub/name)
        else:
            call(viewer+["--output",sub/"events.csv"],sub,env,"viewer")
            files[mode+"/events.csv"]=q.digest(sub/"events.csv")
    raw.unlink()
    result=parse_events(work/"detailed/events.csv",nodes)
    result.update(key=token,identity=descriptor,output_sha=matches[0],clean=baseline,
                  trace=meta if trace else None,files=files,schematic=str(diag) if trace else None)
    q.save(work/"report.json",result)
    q.save(index,dict(key=token,folder=work.name,sha=q.digest(work/"report.json")))
    return work,result


def comparison(base,trial,folder):
    """Compare attribution only. The timing gate takes no profiler values."""
    q.require(base["usable"] and trial["usable"],"Unusable profile")
    for k in ("sdk","tools","input","parser","schema"):
        q.require(base["identity"][k]==trial["identity"][k],"Mismatched profiler "+k)
    q.require(base["output_sha"]==trial["output_sha"],"Diagnostic control differs")
    q.require(base["clean"]["name"]==trial["clean"]["name"],"Profile graph mismatch")
    operators=base["operator_cycles"].keys() | trial["operator_cycles"].keys()
    return dict(folder=str(folder.relative_to(ROOT)),key=trial["key"],work_cycles=trial["total_cycles"],
                positive=trial["positive"],source_count=trial["source_count"],
                work_change_pct=100*(trial["total_cycles"]/base["total_cycles"]-1),
                operator_cycles=trial["operator_cycles"],
                operator_delta={k:(trial["operator_cycles"][k]-base["operator_cycles"][k]
                                    if base["operator_cycles"].get(k) and trial["operator_cycles"].get(k)
                                    else None) for k in sorted(operators)},
                spill=trial["clean"]["blob"]["spillFillBufferSize"],
                trace_spill=trial["trace"]["blob"]["spillFillBufferSize"] if trial["trace"] else None)


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("controls",nargs="+",help="One-grid control labels, e.g. a544x306-o2 b512-o3")
    ap.add_argument("--optrace",action="store_true")
    ap.add_argument("--refresh",action="store_true")
    ap.add_argument("--compile-only",action="store_true")
    ap.add_argument("--jobs",type=int,choices=(1,2,3),default=1,help="Offline compilers, device execution stays serial")
    args=ap.parse_args()
    from scripts.fidelity_cliff import control as locate
    from concurrent.futures import ThreadPoolExecutor
    import re
    q.require(len(set(args.controls))==len(args.controls) and
              all(re.fullmatch("[ab][0-9]+(?:x[0-9]+)?-o[23]",n) for n in args.controls),"Expected unique grid labels")
    bundles=[locate(n) for n in args.controls]
    q.require(all(bundles),"Missing private controls")
    with control.device():
        if args.optrace or args.compile_only:
            with ThreadPoolExecutor(max_workers=args.jobs) as pool:
                for folder in pool.map(trace_context,bundles):
                    print("Ready",folder,flush=True)
        if not args.compile_only:
            for bundle in bundles:
                folder,report=profile(bundle,trace=args.optrace,refresh=args.refresh)
                print(folder,report["positive"],report["operator_cycles"],flush=True)


if __name__=="__main__":
    main()
