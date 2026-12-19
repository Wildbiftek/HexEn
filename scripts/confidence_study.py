"""Offline motion-confidence study. Real local inference, synthetic inputs, no saved parameters."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

import numpy as np

from scripts import fidelity_control as control
from scripts import effect_replay as replay
from scripts.run_universal_overlay import build_overlay, resolve_runtime_sdk, sdk_htp_environment

HOME = replay.HOME.parent / "confidence-study"
W, H = replay.W, replay.H
TILE = 12
FEATURES = ("luma", "chroma", "texture", "guide_error", "guide_tail", "brightness_change",
            "motion", "age", "edit", "edit_abs", "edit_spread", "outside",
            "texture_change", "structure_error", "color_error", "light_agreement", "guide_spread", "edit_peak")


def image(index, seed, kind):
    """A moving chart plus an unrelated holdout with radial motion, occlusion and flashing lights."""
    if kind == "chart":
        return replay.scene(index, seed)
    y, x = np.mgrid[:H, :W].astype(np.float32)
    if kind=="blinds":
        # Never used for fitting. Parallax, fast reversal and a separate foreground.
        t=index if index<24 else index+107
        u=x+43*np.sin(t*.14)+seed
        v=y+8*np.cos(t*.18)
        paper=114+32*np.sin((u+.7*v)*.083)+20*np.cos((u-v)*.04)
        shadow=1-.46*(np.sin(u*.043+v*.012)>0)
        rgb=np.stack((paper*.9,paper,1.25*paper),-1)*shadow[...,None]
        bars=((x-8*t)%151<21)&(y>100)&(y<520)
        rgb[bars]=(127,163,151)
        out=np.full((H,W,4),255,np.uint8)
        out[:,:,:3]=np.clip(rgb,0,255)
        return out
    t = index if index < 24 else 60 + index
    u = x + 18*np.sin(t*.22) + seed
    v = y + t*1.6
    r = np.hypot(u-415, v-250)
    field = 100 + 33*np.sin(.05*r) + 20*np.cos(.06*u-.04*v) + 14*np.sin(.12*v)
    field += 48*((u%117 < 5) | (v%97 < 6))
    field *= .84 + .3*np.cos(.09*t) + .2*(index in (9, 10, 29))
    rgb = np.stack([field+26*np.sin(.09*u),field,field+28*np.cos(.025*r)],-1)
    if kind=="training":
        # Independent rates, phase, hue and geometry from test motion.
        field=112+38*np.sin(.031*(u+.6*v)+seed)+17*np.cos(v*.112)
        field*=1+.12*np.sin(.6*t)
        mask=((x-470-132*np.cos(.22*t))**2+(y-310-60*np.sin(.19*t))**2<98**2)
        rgb=np.stack([.92*field,1.14*field,field],-1)
        rgb[mask]=(173,103,67)
        rgb[401:433,148:778:3]=224
        out=np.full((H,W,4),255,np.uint8)
        out[:,:,:3]=np.clip(rgb,0,255)
        return out
    orb = (x-440-190*np.cos(.2*t))**2 + (y-306)**2 < 82**2
    rgb[orb] = (48, 127, 210)
    rgb[48:56, 85:252] = 240
    out = np.full((H,W,4),255,np.uint8)
    out[:,:,:3] = np.clip(rgb,0,255)
    return out


def block(values):
    """Nine spatial probes per tile, in grid order. Keep the sample cost bounded."""
    h, w = H//TILE, W//TILE
    return values[2::4,2::4].reshape(h,3,w,3,-1).transpose(0,2,1,3,4).reshape(h*w,9,-1)


def features(base, guide, warped, row, grid_height, hz):
    # No synchronous reference or future pixels are available to this function.
    dx = round(row["shift_dx"]*H/grid_height)
    dy = round(row["shift_dy"]*H/grid_height)
    xs, ys = np.arange(W)-dx, np.arange(H)-dy
    outside = ((xs<0)|(xs>=W))[None,:] | ((ys<0)|(ys>=H))[:,None]
    source = block(base).astype(np.float32)
    past = block(guide[ys.clip(0,H-1)[:,None],xs.clip(0,W-1)]).astype(np.float32)
    difference = source-past
    error = np.abs(difference).mean(axis=2)
    delta = block(warped).astype(np.float32)-source
    luma = source.mean(axis=2)
    n = len(source)
    x = np.stack([luma.mean(1),np.ptp(source,axis=2).mean(1),luma.std(1),
                  error.mean(1),error.max(1),difference.mean((1,2)),
                  np.full(n,np.hypot(dx,dy)),np.full(n,row["age_frames"]*1000/hz),
                  delta.mean((1,2)),np.abs(delta).mean((1,2)),delta.std((1,2)),
                  block(outside).mean((1,2)),luma.std(1)-past.mean(2).std(1),
                  difference.mean(2).std(1),difference.std(2).mean(1),
                  (delta*difference).mean((1,2)),past.mean(2).std(1),
                  np.abs(delta).max((1,2))],axis=1)
    return x.astype(np.float32),delta


def clips(work, exe, bundle, env, cases, frames):
    jobs = []
    for name,kind,seed,preset,hz,latency in cases:
        for i in range(frames):
            image(i,seed,kind).tofile(work/f"{name}-{i}.src")
        for mode in ("sync","live"):
            jobs.append(dict(name=name+mode,preset=preset,boost=1.35,native_mode=True,
                temporal=0.,local_motion=True,surface_lock=1,source_fps=hz,
                guarded_pan=True,refine_host="preseta" in bundle.name and preset in ("1x_448","2x_320_384"),
                async_cadence_fps=hz if mode=="live" else 0,npu_latency_ms=latency,
                frames=[dict(in_bgra=str(work/f"{name}-{i}.src"),
                             out_bgra=str(work/f"{name}-{i}.{mode}")) for i in range(frames)]))
    path, report = work/"batch.json", work/"timings.json"
    path.write_text(json.dumps(dict(width=W,height=H,jobs=jobs,report_json=str(report))),encoding="utf8")
    with (work/"runner.log").open("wb") as log:
        subprocess.run([exe,"--config",bundle,"--render-batch",path,"--threads","8"],
                       env=env,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=300)
    return {j["name"]:j["frames"] for j in json.loads(report.read_bytes())["jobs"]}


def rgb(path):
    return np.fromfile(path,np.uint8).reshape(H,W,4)[:,:,:3]


def examples(work,name,rows,grid_height,hz):
    for i,row in enumerate(rows):
        if i<5:
            continue
        source=rgb(work/f"{name}-{i}.src")
        predicted=rgb(work/f"{name}-{i}.live")
        key=row["edit_src_idx"]
        valid=key>=0 and not row["suppressed_edit"] and row["age_frames"] is not None
        if valid:
            if key>i:
                raise ValueError("Noncausal reference")
            x,delta=features(source,rgb(work/f"{name}-{key}.src"),predicted,row,grid_height,hz)
        else:
            x=delta=None
        yield i,x,delta,source,predicted,rgb(work/f"{name}-{i}.sync")


def coefficients(z):
    # The confidence head can only remove light. The signed brightness
    # residual cannot exceed 3 code values, even at full edit strength.
    keep=1/(1+np.exp(-np.clip(z[:,:1],-12,12)))
    return keep,3*np.tanh(z[:,1:2])


def train(x,delta,truth,*,width=12,lighting=True,guard=False,steps=900):
    """Small shared ReLU MLP, trained only on synthetic training scenes."""
    rng=np.random.default_rng(313)
    mean=x.mean(0,dtype=np.float64).astype(np.float32)
    std=x.std(0,dtype=np.float64).clip(.1).astype(np.float32)
    normalized=((x-mean)/std).clip(-5,5)
    # Width zero is a matched two-output linear control.
    params=[rng.normal(0,.02,(width or x.shape[1],2)).astype(np.float32),np.array([2.,0.],np.float32)]
    if width:
        params[:0]=[rng.normal(0,.2,(x.shape[1],width)).astype(np.float32),np.zeros(width,np.float32)]
    m=[np.zeros_like(p) for p in params]
    v=[np.zeros_like(p) for p in params]
    def forward(a):
        hidden=np.maximum(a@params[0]+params[1],0) if width else a
        return hidden,coefficients(hidden@params[-2]+params[-1])
    for step in range(1,steps+1):
        ix=rng.integers(len(x),size=512)
        a=normalized[ix]
        h,(keep,offset)=forward(a)
        if not lighting:
            offset.fill(0)
        d=delta[ix]
        weight=np.minimum(np.abs(d).mean(2,keepdims=True)*.20,1.)
        # The conservative head has a hard identity prior. In each tile
        # reduce existing edits by at most 30% and add at most one code value.
        k,b=(.7+.3*keep,offset/3) if guard else (keep,offset)
        err=k[:,None]*d+weight*b[:,None]-truth[ix]
        # Charbonnier error gives a robust RGB gradient for reveals.
        grad=err/np.sqrt(err*err+1)
        dk=(grad*d).mean((1,2))[:,None]*keep*(1-keep)
        db=(grad*weight).mean((1,2))[:,None]*(3-offset*offset/3)
        if guard:
            dk*=.3
            db/=3
        dz=np.hstack((dk,db if lighting else np.zeros_like(db)))/len(ix)
        grads=[h.T@dz,dz.sum(0)]
        if width:
            dh=(dz@params[-2].T)*(h>0)
            grads[:0]=[a.T@dh,dh.sum(0)]
        for j,g in enumerate(grads):
            m[j]=.9*m[j]+.1*g
            v[j]=.999*v[j]+.001*g*g
            params[j]-=(.004 if step<720 else .001)*m[j]/(np.sqrt(v[j])+1e-6)
    def predict(features):
        _,(keep,offset)=forward(((features-mean)/std).clip(-5,5))
        if guard:
            return .7+.3*keep,offset/3
        return keep,offset if lighting else np.zeros_like(offset)
    return predict


def render(base,warped,keep,offset):
    """Do not paint new pixels where the player rejected the edit."""
    delta=warped.astype(np.float32)-base
    weight=np.minimum(np.abs(delta).mean(2)*.2,1.)
    def expand(grid):
        return grid.reshape(H//TILE,W//TILE).repeat(TILE,0).repeat(TILE,1)
    result=base+delta*expand(keep)[...,None]+(weight*expand(offset))[...,None]
    return np.rint(result.clip(0,255)).astype(np.uint8)


def metrics(sequence,models):
    from collections import defaultdict
    stats={key:defaultdict(list) for key in models}
    last={}
    active=0
    for i,x,_,base,warped,ref in sequence:
        active+=int(x is not None)
        for key,predict in models.items():
            out=warped
            if x is not None and predict is not None:
                start=time.perf_counter()
                keep,offset=predict(x)
                stats[key]["numpy_ms"].append((time.perf_counter()-start)*1000)
                out=render(base,warped,keep,offset)
            err=out.astype(np.int16)-ref
            s=stats[key]
            s["mae"].append(np.abs(err).mean())
            s["strength"].append(np.abs(out.astype(np.int16)-base).mean())
            if key in last:
                s["temporal"].append(np.abs(err-last[key]).mean())
            last[key]=err
            if i in (8,9,10,19,20,24,25):
                s["transition"].append(s["mae"][-1])
    return dict(active=active,frames=len(stats["player"]["mae"]),
                scores={k:{m:float(np.mean(a)) for m,a in vals.items()} for k,vals in stats.items()})


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames",type=int,choices=range(30,41),default=36)
    args=parser.parse_args()
    # Fixed split by whole clip. The radial sequence is never used for fitting.
    cases=[("train1","chart",3,"1x_448",60,37),("train2","chart",17,"1x_448",30,37),
           ("train3","chart",23,"2x_320_384",30,53),
           ("train4","training",12,"1x_448",60,37),("train5","training",20,"2x_320_384",30,53),
           ("train6","training",7,"1x_512",60,49),
           ("held","chart",8,"1x_448",60,37),("radial","orbit",19,"1x_448",60,37),
           ("pair","orbit",38,"2x_320_384",30,53),("larger","chart",28,"1x_512",60,49),
           ("blind","blinds",61,"1x_448",60,37),("blindpair","blinds",97,"2x_320_384",30,53)]
    bundle=control.bundle("a")
    grids={g["res_key"]:g["valid"][1] for g in json.loads((bundle/"unified_manifest.json").read_bytes())["graphs"]}
    sdk,_=resolve_runtime_sdk(bundle_dir=bundle)
    exe=build_overlay()
    out=HOME/str(time.time_ns())
    out.mkdir(parents=True)
    print(out.name,flush=True)
    rng=np.random.default_rng(791)
    with control.device(),tempfile.TemporaryDirectory(dir=out) as tmp:
        work=Path(tmp)
        reports=clips(work,exe,bundle,sdk_htp_environment(sdk),cases,args.frames)
        def stream(case):
            name,_,_,preset,hz,_=case
            return examples(work,name,reports[name+"live"],grids[preset.split("_")[-1]],hz)
        samples=[]
        for case in (c for c in cases if c[0].startswith("train")):
            for _,x,delta,base,_,ref in stream(case):
                if x is not None:
                    chosen=rng.choice(len(x),size=768,replace=False)
                    goal=block(ref).astype(np.float32)-block(base)
                    samples.append((x[chosen],delta[chosen],goal[chosen]))
        x,d,y=[np.concatenate(items) for items in zip(*samples)]
        print("Training tiles",len(x),flush=True)
        # A pure attenuation control separates learning from simply turning
        # the effect down. Fit the L1-optimal constant using only train tiles.
        grid=np.linspace(.4,1,61,dtype=np.float32)
        scale=min(grid,key=lambda g:np.abs(y-d*g).mean())
        print("Constant gain",float(scale),flush=True)
        def constant(features):
            return np.full((len(features),1),scale),np.zeros((len(features),1),np.float32)
        models={"player":None,"fixed":constant,"linear":train(x,d,y,width=0),"confidence":train(x,d,y,lighting=False),
                "joint":train(x,d,y),"bounded":train(x,d,y,guard=True)}
        results={}
        for case in (c for c in cases if not c[0].startswith("train")):
            name=case[0]
            results[name]=metrics(stream(case),models)
            print(name,results[name]["active"],{k:round(v["mae"],4) for k,v in results[name]["scores"].items()},flush=True)
        (out/"results.json").write_text(json.dumps(dict(cases=cases,frames=args.frames,
            training_tiles=len(x),fixed_gain=float(scale),features=FEATURES,results=results),indent=2,allow_nan=False),encoding="utf8")


if __name__=="__main__":
    main()
