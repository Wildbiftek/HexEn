"""Profile native and learned midpoint preparation without touching a live display."""
import argparse
import json
from pathlib import Path
import statistics
import subprocess
import tempfile
import time

import numpy as np

from scripts import fidelity_control as fc
from scripts.motion_htp import HOME
from scripts.run_universal_overlay import build_overlay


def render(root, exe, bundle, n, env, tag, w=2880, h=1800):
    """Two repeating endpoints, including the reverse direction. Reuse RAM and files."""
    x=np.arange(w+6,dtype=np.float32)[None,:]
    y=np.arange(h,dtype=np.float32)[:,None]
    luma=105+25*np.sin(x*.104+y*.07)+28*np.cos(x*.19-y*.14)+19*np.sin(x*.51+y*.11)
    pixels=np.stack([luma-14,luma,luma+24,np.full_like(luma,255)],-1).astype('u1')
    results={}
    with tempfile.TemporaryDirectory(dir=root) as work:
        tmp=Path(work)
        files={}
        cases=[("integer",6),("odd",5),("fractional",4.5),("still",0)]
        def shifted(dx):
            x0=int(dx)
            left=pixels[:,x0:x0+w]
            if dx==x0:
                return left
            f=np.float32(dx-x0)
            return ((np.float32(1)-f)*left+f*pixels[:,x0+1:x0+1+w]).astype("u1")
        for name,dx in cases:
            files[dx]=tmp/f"source-{name}"
            shifted(dx).tofile(files[dx])
        # Only a small moving object changes. Include neither a pan hint
        # nor an assumption that all 9,000 tiles need the large grid.
        patch=np.s_[h//4:h//4+h//6,w//4:w//4+w//8]
        part=shifted(0).copy()
        part[patch]=shifted(4.5)[patch]
        files["patch"]=tmp/"source-patch"
        part.tofile(files["patch"])
        cases.append(("patch","patch"))
        for name,dx in cases:
            if dx=="patch":
                target=shifted(0)[...,:3].copy()
                target[patch]=shifted(2.25)[patch][...,:3]
            else:
                target=shifted(dx/2)[...,:3]
            for learned in (False,True):
                key=f"{tag}-{name}-"+("htp" if learned else "cpu")
                spec=tmp/"spec.json"
                report=root/(key+".json")
                frames=[dict(in_bgra=str(files[dx if i%2 else 0]),out_bgra=str(tmp/f"output{i%2}"))
                        for i in range(n+5)]
                spec.write_text(json.dumps(dict(width=w,height=h,frames=frames,report_json=str(report))))
                cmd=[exe,"--frame-gen-only","--render-batch",spec]
                if learned:
                    cmd+=["--htp-motion",bundle]
                with (root/(key+".log")).open("wb") as log:
                    subprocess.run(cmd,env=env,check=True,timeout=120,stdout=log,stderr=subprocess.STDOUT)
                data=json.loads(report.read_bytes())
                times=[row["ms"] for row in data["frames"][5:] if row["emitted"]]
                if len(times)!=n:
                    raise ValueError("Missing replay samples")
                field=data["htp_motion"] or {}
                if learned and (field["failed"] or field["arch"]!=81 or
                                (dx==4.5 and not field["delivered"] and not field.get("filtered_tiles"))):
                    raise ValueError("Missing V81 motion execution")
                if learned and "small_batches" in field:
                    if dx=="patch" and (not field["small_batches"] or not field["delivered"]):
                        raise ValueError("Sparse case did not deliver a compact result")
                    if dx in (5,6) and (field["executed"] or not field["pan_tiles"]):
                        raise ValueError("Exact pan unexpectedly invoked the motion graph")
                errors=[]
                for side in (0,1):
                    out=np.fromfile(tmp/f"output{side}",np.uint8).reshape(h,w,4)
                    errors.append(float(np.abs(out[..., :3].astype(np.int16)-target).mean()))
                mae=errors[(n+4)%2]
                if dx in (4.5,5,6) and "filtered_tiles" in field and max(errors)>2:
                    raise ValueError("Pan failed the forward/reverse midpoint error check")
                results[key]=dict(median=statistics.median(times),p95=float(np.percentile(times,95)),
                                  last_midpoint_mae=mae,directional_mae=errors,**field)
                print(key,round(statistics.median(times),3),mae,field.get("executed"),
                      field.get("feature_worker_ms"),field.get("pan_tiles"),flush=True)
    return results


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("bundle",type=Path)
    p.add_argument("--player",type=Path)
    p.add_argument("--samples",type=int,default=32)
    a=p.parse_args()
    if a.samples<4:
        p.error("Use at least 4 samples")
    root=HOME/f"profile-{time.time_ns()}"
    root.mkdir(parents=True)
    print(root.name,flush=True)
    env=fc.sdk_htp_environment(fc.resolve_runtime_sdk()[0])
    with fc.device():
        results=render(root,a.player or build_overlay(),a.bundle.resolve(),a.samples,env,"player")
    (root/"summary.json").write_text(json.dumps(results,indent=2))


if __name__=="__main__":
    main()
