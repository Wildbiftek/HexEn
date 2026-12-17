"""Check complete ladder timings and rendered checksums in the ordinary player."""
from pathlib import Path
from statistics import median
import math
import os
import subprocess
import tempfile

from scripts import gap_validate as v
from scripts.fidelity_control import q


def summarize(rows, expected_calls, warmup, count):
    q.require(len(rows)==warmup+count and all(r["npu_calls"]==expected_calls and
              r["processing_ms"]>=r["qnn_ms"]>0 for r in rows),"Incomplete pass or unexpected reuse")
    def stats(key):
        a=sorted(r[key] for r in rows[warmup:])
        return dict(median=median(a),p95=a[math.ceil(.95*count)-1])
    return dict(qnn=stats("qnn_ms"),processing=stats("processing_ms"),
                hashes=[r["out_fnv64"] for r in rows])


def run(home,frames,exe,env,root,warmup,count,reverse,focus=None,*,preset_id=None):
    presets=q.read(home/"unified_manifest.json")["presets"]
    if preset_id:
        presets=[p for p in presets if p["id"]==preset_id]
        q.require(len(presets)==1,"Missing or duplicate requested preset")
    if focus:
        presets=[p for p in presets if focus in (p["pass1"],p.get("pass2"))]
        q.require(bool(presets),"Requested grid absent from preset list")
    jobs=[]
    for r in presets[::-1] if reverse else presets:
        jobs.append(dict(name=r["id"],preset=r["id"],native_mode=True,boost=1.,temporal=.30,
                         temporal_reprojection=True,reset_temporal_per_frame=False,
                         frames=[dict(in_bgra=str(frames[i%len(frames)]),out_bgra=os.devnull)
                                 for i in range(warmup+count)]))
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        work=Path(tmp)
        q.save(work/"jobs.json",dict(jobs=jobs,report_json=str(work/"report.json")))
        with (root/"playback.log").open("w") as log:
            subprocess.run([exe,"--config",home,"--threads","8","--render-batch",work/"jobs.json"],
                           env=env,cwd=v.c.ROOT,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=600)
        results=q.read(work/"report.json")["jobs"]
    q.require([r["working_preset"] for r in results]==[j["preset"] for j in jobs],"Unexpected preset")
    expected={r["id"]:2 if r["is_2x"] else 1 for r in presets}
    return {r["name"]:summarize(r["frames"],expected[r["name"]],warmup,count) for r in results}


def compare(pairs):
    data={}
    for pid in pairs[0]["control"]:
        a,b=([p[arm][pid] for p in pairs] for arm in ("control","trial"))
        q.require(all(x["hashes"]==a[0]["hashes"] for x in a+b),"Playback mismatch at "+pid)
        def summarize_arm(arm):
            return {s:{k:median(x[s][k] for x in arm) for k in ("median","p95")} for s in ("qnn","processing")}
        x,y=summarize_arm(a),summarize_arm(b)
        data[pid]=dict(control=x,trial=y,wins=sum(i["qnn"]["median"]>j["qnn"]["median"] for i,j in zip(a,b)),
                       reduction_pct=100*(1-y["qnn"]["median"]/x["qnn"]["median"]))
    return data


def native_arm64():
    # A Windows shell may supply its own PROCESSOR_ARCHITECTURE to Python.
    # Ask the kernel which machine runs the native player and QNN binaries.
    if os.name!="nt":
        return False
    import ctypes
    process,native=ctypes.c_ushort(),ctypes.c_ushort()
    kernel=ctypes.WinDLL("kernel32")
    ok=kernel.IsWow64Process2(ctypes.c_void_p(-1),ctypes.byref(process),ctypes.byref(native))
    return bool(ok and native.value==0xaa64)  # IMAGE_FILE_MACHINE_ARM64


def matches(record,artifacts,platform,validator):
    def digest(system):
        return v.c.key([*artifacts,system,validator])
    if digest(platform)==record:
        return True
    return (platform["arch"]=="AMD64" and native_arm64()
            and digest(dict(platform,arch="ARM64"))==record)


def evidence(mode):
    trial=v.locate(mode)
    base=v.cliff.control("a-full")
    record=q.read(trial.parent/"verification.json")
    q.require(record["verified"] and record["mode"]==mode and not record["timing"]["rejected"]
              and record["locked"]["tier"]=="byte-matched" and v.match(base,trial)==record["parts"],
              "Full validation required")
    exe=v.build_overlay()
    artifacts=[record["dataset"],q.digest(exe),q.digest(v.player.binary()),q.digest(v.replay.binary()),
               v.c.fingerprint(trial),v.c.fingerprint(base)]
    q.require(matches(record["key"],artifacts,v.val.platform(),q.digest(Path(v.__file__))),
              "Bundle, platform or executable changed since verification")
    return base,trial,exe,record


def benchmark(mode,data):
    base,trial,exe,record=evidence(mode)
    q.require(v.player.validate_split(data)==record["dataset"],"Validation set changed")
    return measure(base,trial,exe,data,trial.parent,record["key"])


def measure(base,trial,exe,data,root,key):
    presets=q.read(base/"unified_manifest.json")["presets"]
    frames=next(iter(data["validation"].values()))
    env=v.c.tools()[1]
    arms={"control":base,"trial":trial}
    result=dict(key=key,warmup=8,count=24,rounds=[],renders=0)
    with v.c.device():
        for i in range(4):
            pair={}
            for label in q.order(list(arms),i):
                pair[label]=run(arms[label],frames,exe,env,root,result["warmup"],result["count"],i%2)
                q.require(len(pair[label])==len(presets)==12,"Incomplete preset matrix")
                print(i,label,round(pair[label]["1x_640"]["qnn"]["median"],3),flush=True)
            result["rounds"].append(pair)
            result["renders"]+=len(presets)*(result["warmup"]+result["count"])
            result["stats"]=compare(result["rounds"])
            q.save(root/"playback.json",result)
    return result


def command(mode):
    _,trial,_,record=evidence(mode)
    result=q.read(trial.parent/"playback.json")
    q.require(result["key"]==record["key"] and len(result["rounds"])==4 and
              result["stats"]==compare(result["rounds"]),"Missing or stale playback confirmation")
    for name,r in result["stats"].items():
        if "640" in name:
            q.require(r["reduction_pct"]>=1 and r["wins"]>=3 and
                      r["trial"]["qnn"]["p95"]<=r["control"]["qnn"]["p95"],"Playback regression at "+name)
    print("Local trial only. Start normally for installed profiles.")
    print(r".\HexEn.ps1 --config",trial.relative_to(v.c.ROOT),"--preset 1x_640 --attention stock --no-prefs --no-auto-preset")
