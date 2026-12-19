"""Measure real V81 refinement on generated midpoints and stale correction playback."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import time

import numpy as np

from scripts import fidelity_control as fc
from scripts.effect_replay import W,H,scene
from scripts.motion_htp import HOME
from scripts.run_universal_overlay import build_overlay
from scripts.tune_npu_strips import save, read, require


def fractional(t,seed):
    """Held-out translation, parallax, occlusion, exposure and stationary text."""
    y,x=np.mgrid[:H,:W].astype(np.float32)
    tick=t%24
    u=x+tick*(2.5 if t<24 else -4.5)+seed*.17
    v=y+tick*(.5 if t<24 else 1.5)
    base=118+27*np.sin(.113*u+.06*v)+31*np.cos(.184*v-.055*u)+19*np.sin(.55*u)*np.sin(.41*v)
    pic=np.empty((H,W,4),np.uint8)
    bg=np.stack([base+25*np.cos(u*.03),base,base+30*np.cos(v*.1)],-1)
    if t>=24:
        bg=241-bg[...,::-1]
    z=x-6.5*tick-345
    object_mask=z*z+(y-300)**2<112**2
    bg[object_mask]=np.stack([69+25*np.cos(z*.23),80+20*np.sin(y*.11),192+24*np.sin(z*.33)],-1)[object_mask]
    pic[...,:3]=np.clip(bg*(1+.075*np.sin(.17*tick)),0,255)
    pic[65:71,100:330,:3]=238
    pic[...,3]=255
    return pic


def score(out,target):
    e=np.abs(out[...,:3].astype(np.int16)-target[...,:3])
    return dict(mae=float(e.mean()),hud=float(e[63:73,95:335].mean()),
                moving=float(e[154:397,245:515].mean()))


def load(path):
    return np.fromfile(path,np.uint8).reshape(H,W,4)


def summarize(samples,times):
    require(len(samples)>0 and len(times)>0,"No measured images")
    return {**{key:round(float(np.mean([s[key] for s in samples])),6) for key in samples[0]},
            "n":len(samples),"median_ms":float(np.median(times)),"p95_ms":float(np.percentile(times,95))}


def verify(report):
    require(report["backend"]=="QnnHtp" and report["arch"]==81 and report["ion"] and
            not report["failed"] and report["executed"]>=report["delivered"]>0,"No verified V81 execution")


def run(exe,env,bundle,out,case,seed,standalone):
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        w=Path(tmp)
        frames=[]
        for i in range(41):
            p=w/f"s{i}"
            case(i,seed).tofile(p)
            frames.append(p)
        spec=w/"spec.json"
        log=w/"stats.json"
        def launch(args):
            with (out/f"{case.__name__}-{seed}.log").open("ab") as f:
                subprocess.run([exe,*args,"--render-batch",spec],env=env,check=True,timeout=150,
                               stdout=f,stderr=subprocess.STDOUT)
            return read(log)
        results={}
        for mode in ("cpu","htp"):
            pairs=[dict(in_bgra=str(p),out_bgra=str(w/f"{mode}-{i}")) for i,p in enumerate(frames[::2])]
            save(spec,dict(width=W,height=H,report_json=str(log),frames=pairs))
            report=launch(["--frame-gen-only",*(["--htp-motion",bundle] if mode=="htp" else [])])
            if mode=="htp":
                verify(report["htp_motion"])
            samples,times,held=[],[],[]
            for i,row in enumerate(report["frames"]):
                if i<3:
                    continue
                if not row["emitted"]:
                    held.append(2*i-1)
                    continue
                samples.append(score(load(pairs[i]["out_bgra"]),load(frames[2*i-1])))
                times.append(row["ms"])
            results[mode]=dict(**summarize(samples,times),held=held,htp=report["htp_motion"])
        require(results["cpu"]["held"]==results["htp"]["held"],"Cut handling changed")
        if standalone:
            return results
        jobs=[]
        for label,rate,learned in [("sync",0,False),("half",15,False),("half_htp",15,True),
                                   ("quarter_htp",7.5,True),("quarter",7.5,False)]:
            jobs.append(dict(name=label,preset="2x_320_384",native_mode=True,surface_lock=1,
                             boost=1.35,temporal=0.,local_motion=True,guarded_pan=True,refine_host=True,
                             effect_prediction=bool(rate),htp_motion=learned,
                             source_fps=30,async_cadence_fps=rate,npu_latency_ms=53,
                             frames=[dict(in_bgra=str(p),out_bgra=str(w/f"{label}-{i}"))
                                     for i,p in enumerate(frames)]))
        save(spec,dict(width=W,height=H,jobs=jobs,report_json=str(log)))
        result=launch(["--config",fc.bundle("a"),"--threads","8","--htp-motion",bundle])
        timelines={}
        prior={}
        for job in result["jobs"][1:]:
            label=job["name"]
            samples,times=[],[]
            prev=None
            for i,row in enumerate(job["frames"]):
                if i<6:
                    continue
                a=load(w/f"{label}-{i}")
                b=load(w/f"sync-{i}")
                diff=a[...,:3].astype(np.int16)-b[...,:3]
                values=score(a,b)
                if prev is not None:
                    values["temporal"]=float(np.abs(diff-prev).mean())
                    samples.append(values)
                prev=diff
                times.append(row["local_motion_ms"])
            timelines[label]=[r["edit_src_idx"] for r in job["frames"]]
            results[label]=dict(**summarize(samples,times),suppressed=sum(r["suppressed_edit"] for r in job["frames"]))
            if label.endswith("_htp"):
                # The native session spans jobs. Never let a previous
                # cadence's successful execution qualify the next one.
                total=job["htp_motion_total"]
                stats=dict(total)
                for k in ("delivered","executed","requests","deferred","busy","expired",
                          "oversized","backoff_skips","examined","eligible","overflow","accepted_tiles","pack_ms","wait_ms","qnn_ms",
                          "pan_frames","pan_tiles","filtered_tiles","small_batches","packed","empty",
                          "search_worker_ms","feature_worker_ms","validate_ms",
                          "pan_search_ms","pan_feature_ms"):
                    if k in stats:
                        stats[k]-=prior.get(k,0)
                verify(stats)
                results[label]["htp"]=stats
                prior=total
        for rate in ("half","quarter"):
            require(timelines[rate]==timelines[rate+"_htp"],"Mismatched keyframes")
        return results


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("bundle",type=Path)
    p.add_argument("--seeds",type=int,nargs="+",default=[11,29])
    p.add_argument("--standalone-only",action="store_true")
    args=p.parse_args()
    out=HOME/f"replay-{time.time_ns()}"
    out.mkdir(parents=True)
    print(out.name,flush=True)
    exe=build_overlay()
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    with fc.device():
        for seed in args.seeds:
            for case in (scene,fractional):
                result=run(exe,env,args.bundle.resolve(),out,case,seed,args.standalone_only)
                save(out/f"{case.__name__}-{seed}.json",result)
                for name,r in result.items():
                    print(seed,case.__name__,name,r["mae"],round(r["median_ms"],3),
                          (r.get("htp") or {}).get("accepted_tiles"),flush=True)


if __name__=="__main__":
    main()
