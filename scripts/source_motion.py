"""Estimate effect transport on intervening generated source frames. No game inputs."""
import json
from pathlib import Path
import tempfile
import time

import numpy as np

from scripts.sync_midpoint import (HOME, W, H, build_overlay, control, resolve_runtime_sdk,
                                   scene, sdk_htp_environment, sync_frames)

TILE = 24


def estimate(previous, current):
    """Backward motion from original pixels only. One vector per 24x24 block."""
    if previous.shape!=current.shape or previous.ndim!=2 or any(d%TILE for d in current.shape):
        raise ValueError("Expected equal, tile-aligned luma planes")
    h,w=current.shape
    y,x=np.mgrid[0:h:TILE,0:w:TILE].reshape(2,-1,1)
    sy,sx=np.mgrid[2:TILE:5,2:TILE:5].reshape(2,1,-1)
    y,x=y+sy,x+sx
    src=current[y,x]
    target=np.pad(previous,24,mode="edge")
    n=len(src)
    dx,dy=np.zeros((2,n),np.int32)
    best=np.full(n,np.inf)
    for step,radius in ((4,4),(2,1),(1,1)):
        px,py=dx.copy(),dy.copy()
        for j in range(-radius,radius+1):
            for i in range(-radius,radius+1):
                u,v=px+i*step,py+j*step
                other=target[24+y+v[:,None],24+x+u[:,None]]
                error=np.minimum(40,np.abs(src-other)).mean(1)+.08*(abs(u)+abs(v))
                update=error<best
                best[update]=error[update]
                dx[update],dy[update]=u[update],v[update]
    return np.stack([dy,dx],axis=-1).reshape(h//TILE,w//TILE,2)


def transport(sources, edits, fields, first, last):
    """Trace backward, then sample the original correction only once."""
    h,w=sources[last].shape[:2]
    y,x=np.indices((h,w),dtype=np.int32)
    valid=np.ones((h,w),bool)
    for field in fields:
        shift=field[y//TILE,x//TILE]
        y+=shift[...,0]
        x+=shift[...,1]
        valid&=(x>=0)&(x<w)&(y>=0)&(y<h)
        np.clip(x,0,w-1,out=x)
        np.clip(y,0,h-1,out=y)
    error=np.abs(sources[first][y,x]-sources[last]).mean(2)
    valid&=error<32
    return edits[first][y,x]*valid[...,None],float(valid.mean())


def study(sources, edits):
    # Sample the same endpoints for every arm. No recursive resampling of edits.
    luma=[x.mean(2,dtype=np.float32) for x in sources]
    steps=[estimate(a,b) for a,b in zip(luma,luma[1:])]
    rows=[]
    for lag in (2,4):
        for end in range(6,len(sources)):
            first=end-lag
            direct=estimate(luma[first],luma[end])
            multi=steps[first:end][::-1]
            for name,fields in (("direct",[direct]),("chain",multi)):
                moved,coverage=transport(sources,edits,fields,first,end)
                error=np.abs(moved-edits[end])
                rows.append(dict(end=end,lag=lag,arm=name,cut=first<24<=end,coverage=coverage,
                                 mae=float(error.mean()),moving=float(error[154:397,245:515].mean()),
                                 bypass=float(np.abs(edits[end]).mean())))
    return rows


def main():
    bundle=control.bundle("a")
    env=sdk_htp_environment(resolve_runtime_sdk(bundle_dir=bundle)[0])
    player=build_overlay()
    out=HOME/str(time.time_ns())
    out.mkdir(parents=True)
    print(out.name,flush=True)
    for seed in (11,29):
        with control.device(),tempfile.TemporaryDirectory(dir=out) as tmp:
            work=Path(tmp)
            sync_frames(work,player,bundle,env,seed)
            sources=[scene(i,seed)[...,:3].astype(np.int16) for i in range(35)]
            edits=[np.fromfile(work/f"frame-{i}",np.uint8).reshape(H,W,4)[...,:3]-src
                   for i,src in enumerate(sources)]
        rows=study(sources,edits)
        (out/f"motion-{seed}.json").write_text(json.dumps(rows,indent=2))
        for lag in (2,4):
            for arm in ("direct","chain"):
                group=[r for r in rows if r["lag"]==lag and r["arm"]==arm and not r["cut"]]
                print(seed,lag,arm,*[round(np.mean([r[k] for r in group]),4)
                      for k in ("mae","moving","coverage","bypass")],flush=True)


if __name__=="__main__":
    main()
