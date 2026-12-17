"""Local temporal input lab. Only metrics and generated-scene comparisons leave scratch."""
import argparse
import json
import math
import os
from pathlib import Path
import statistics
import subprocess
import tempfile

import numpy as np
from PIL import Image, ImageDraw
from scripts import fidelity_control as control
from scripts.fidelity_probe import binary

ROOT = control.ROOT
HOME = ROOT/"results"/"neural-history"
GRID = (320,192)
W,H = 960,576


def save(path, obj):
    path.write_text(json.dumps(obj,indent=2,allow_nan=False,default=lambda x:x.item()), encoding="utf8")


def bgra(img):
    a=np.asarray(img)
    return np.dstack((a[:,:,::-1],np.full(a.shape[:2],255,np.uint8)))


def textures():
    rng=np.random.default_rng(3108)
    y,x=np.mgrid[:H,:W+360]
    # Slatted sunlit facade, shadowed brick joints, irregular foliage and a moving fabric awning.
    brick=(x+((y//48)%2)*54)%108
    joints=np.minimum(brick,y%48)<3
    light=np.clip(.7+.32*np.sin((x+y*.6)/140)+.09*np.cos(y/28),.32,1)
    wall=np.array([201,146,104])*light[...,None]+rng.normal(0,6,(*x.shape,1))
    wall[joints]*=.58
    im=Image.fromarray(np.clip(wall,0,255).astype('uint8'))
    draw=ImageDraw.Draw(im)
    for i in range(30,W+360,255):
        draw.rounded_rectangle((i,85,i+145,388),radius=63,fill="#212636",outline="#583a32",width=10)
        draw.rounded_rectangle((i+13,104,i+133,375),radius=55,outline="#b97d48",width=4)
        for j in range(i+33,i+126,19):
            draw.line((j,141,j,358),fill="#95715a",width=3)
        draw.line((i+2,380,i+143,380),fill="#ffdea2",width=7)
    for _ in range(2400):
        x0=int(rng.integers(im.width))
        y0=int(rng.integers(38+int(55*(1+math.sin(x0/71)))))
        r=int(rng.integers(2,11))
        draw.ellipse((x0,y0,x0+r*2,y0+r),fill=("#193d35","#568142","#9bb545","#395631")[r%4])
    for i in range(0,im.width,20):
        draw.polygon([(i,H),(i,480),(i+6,468),(i+12,480),(i+12,H)],fill="#503932",outline="#f4b469")
    draw.rectangle((0,508,im.width,524),fill="#372828",outline="#eab687",width=2)
    y,x=np.mgrid[:227,:218]
    cloth=(.72+.22*np.sin(x*.17+y*.026)+.045*np.cos(x*1.61+y*.4))[...,None]*np.array([69,157,193])
    cloth[::19]*=.66
    cloth[20:26]=[229,187,116]
    cloth[-26:-20]=[242,212,129]
    return np.asarray(im),np.clip(cloth,0,255).astype(np.uint8)


def scene(i, assets):
    wall,cloth=assets
    # Exact backward vectors, in source pixels. HUD has its own stationary layer.
    def offsets(k):
        t=max(0,k-3)
        return min(t,12)*3+min(max(t-12,0),5)*12+max(t-17,0)*4, 225+min(t,19)*6
    shift,box=offsets(i)
    prev,oldbox=offsets(max(i-1,0))
    img=wall[:,shift:shift+W].copy()
    if i>=24:
        img=255-img[:,:,::-1]
    if i==21:
        img=(img*.53).astype(np.uint8)
    img[203:430,box:box+218]=cloth
    img[64:80,48:263]=[17,29,47]
    img[68:76,52:224]=[244,185,64]
    y,x=np.mgrid[:H,:W]
    def layer(x,b):
        return np.where((y>=64)&(y<80)&(x>=48)&(x<263),2,
                        ((y>=203)&(y<430)&(x>=b)&(x<b+218)).astype(int))
    ids=layer(x,box)
    dx=np.choose(ids,[shift-prev,oldbox-box,0])
    px=x+dx
    visible=(px>=0)&(px<W)&(ids==layer(px,oldbox))&(i not in (0,21,22,24))
    return bgra(img),ids,dx,visible


def run(exe, family, tmp, jobs, size=(W,H), bundle=None):
    spec=tmp/"batch.json"
    report=tmp/"report.json"
    save(spec,dict(width=size[0],height=size[1],jobs=jobs,report_json=str(report)))
    with (tmp/"player.log").open("w") as log:
        p=subprocess.run([exe,"--config",bundle or control.bundle(family),"--threads","8","--render-batch",spec],
                         cwd=ROOT,env=control.tools()[1],stdout=log,stderr=subprocess.STDOUT,timeout=1200)
    if p.returncode:
        raise RuntimeError((tmp/"player.log").read_text(errors="replace")[-600:])
    rows=json.loads(report.read_bytes())["jobs"]
    assert [r["name"] for r in rows]==[j["name"] for j in jobs]
    return {r["name"]:r["frames"] for r in rows}


def job(name,files,config,temporal=0.,preset="1x_320",trace=True,images=False,scratch=None):
    frames=[]
    for i,f in enumerate(files):
        stem=(scratch or f.parent)/f"{name}-{i}"
        frame=dict(in_bgra=str(f),out_bgra=str(stem)+".bgra" if images else os.devnull,
                   source_id=i+1,source_ms=1000.*i/60)
        if trace:
            frame["trace"]=str(stem)
        frames.append(frame)
    return dict(name=name,preset=preset,frames=frames,temporal=temporal,native_mode=True,
                boost=1.,reset_temporal_per_frame=False,neural_history=config)


def manifest(family, grid=320):
    home=control.bundle(family)
    return next(g for g in json.loads((home/"unified_manifest.json").read_bytes())["graphs"] if g["res_key"]==str(grid))


def tr(tmp,label,frame,name,dtype="<f4"):
    return np.fromfile(tmp/f"{label}-{frame}.{name}",dtype=dtype)


def sensitivity(exe,family,tmp,files):
    cfgs={"reset":{}, "zero":dict(variant=4,strength=0), "source":dict(variant=4,source=1),
          "raw":dict(variant=4,source=2), "neural":dict(variant=4),
          "bright":dict(variant=4,fault=1), "tint":dict(variant=4,fault=2),
          "offset":dict(variant=4,fault=3),"noise":dict(variant=4,fault=5),
          "small":dict(variant=4,fault=1,perturb=.002),"weak":dict(variant=4,strength=.125),
          "full":dict(variant=4,strength=1.),"round":dict(variant=4,precision=1),
          "float":dict(variant=4,precision=2)}
    jobs=[job(k,files[:3],cfg,images=True) for k,cfg in cfgs.items()]
    result=run(exe,family,tmp,jobs)
    g=manifest(family)
    def tensors(label,i=2):
        return (tr(tmp,label,i,"input","<u2").astype(float),
                tr(tmp,label,i,"raw","<u2").astype(float).reshape(-1,4),
                tr(tmp,label,i,"bgra","u1").astype(float).reshape(-1,4)[:,:3])
    base=tensors("reset")
    metrics={}
    for label,frames in result.items():
        assert all(r["npu_calls"]==1 for r in frames)
        assert frames[0]["out_fnv64"]==result["reset"][0]["out_fnv64"]
        assert all(np.array_equal(a,b) for a,b in zip(tensors(label,0),tensors("reset",0)))
        values=tensors(label)
        if label=="zero":
            assert all(np.array_equal(a,b) for a,b in zip(base,values))
        lift,raw,rendered=[abs(a-b) for a,b in zip(values,base)]
        metrics[label]=dict(lift_changed=np.mean(lift>0),lift_mae=lift.mean()*g["in_scale"],
            lift_rails=np.mean((values[0]==0)|(values[0]==65535)),
            head_rails=np.mean((values[1]==0)|(values[1]==65535)),
            rgb_mae=raw[:,:3].mean()*g["out_scale"]*255/4,
            logit_mae=raw[:,3].mean()*g["out_scale"],render_mae=rendered.mean(),
            changed=np.mean(np.any(rendered>0,axis=1)))
    q=tr(tmp,"neural",0,"raw","<u2").reshape(-1,4).astype(np.float64)
    src=tr(tmp,"neural",0,"proxy").reshape(-1,3)
    independent=np.clip(src+(q[:,:3]-g["out_zp"])*g["out_scale"]/4,0,1)
    def truncated(value):
        nearest=value.astype(np.float16)
        return np.where(nearest.astype(float)>value,np.nextafter(nearest,np.float16(0)),nearest).astype(float)
    trunc=truncated(independent)
    # Static identity warp. Isolate FP64 decode and learned blend arithmetic
    # using exactly the same head codes and source validity as the device.
    previous=trunc
    recurrent_checks=[]
    scale=.73974609375 if family=="a" else .76708984375
    for idx in (1,2):
        codes=tr(tmp,"neural",idx,"raw","<u2").reshape(-1,4).astype(float)
        raw=(codes-g["out_zp"])*g["out_scale"]
        confidence=tr(tmp,"neural",idx,"confidence").reshape(-1,1).astype(float)
        alpha=confidence*scale/(1+np.exp(-raw[:,3:]))
        predicted=np.clip(src+raw[:,:3]/4,0,1)
        previous=truncated(predicted+alpha*(previous-predicted))
        actual=tr(tmp,"neural",idx,"neural").reshape(-1,3)
        delta=abs(previous-actual)
        recurrent_checks.append(dict(agreement=np.mean(delta==0),mae=delta.mean(),maximum=delta.max()))
        assert delta.max()<=.001
    stored=tr(tmp,"neural",0,"neural").reshape(-1,3)
    proxy_edit=src+tr(tmp,"neural",0,"edit").reshape(-1,3)
    diff=abs(stored-tr(tmp,"neural",2,"neural").reshape(-1,3))
    weights=np.fromfile(control.bundle(family)/g["weights_file"],"<f4",count=512,offset=52).reshape(16,32).astype('f2').astype(float)
    report=dict(probes=metrics,recurrent_reference=recurrent_checks,current_l2=float(np.linalg.norm(weights[4:7])),
                history_l2=float(np.linalg.norm(weights[7:10])),
                first_trunc_agreement=np.mean(trunc==stored),
                proxy_edit_equal=np.mean(proxy_edit==stored),
                recurrent_proxy_edit_equal=np.mean(tr(tmp,"neural",2,"proxy")+tr(tmp,"neural",2,"edit")==tr(tmp,"neural",2,"neural")),
                max_half_error=abs(stored-trunc).max().item(),static_change=diff.mean()*255)
    save(HOME/f"{family}-sensitivity.json",report)
    print(family,"sensitivity",metrics["neural"],flush=True)


def rendered(tmp,label,i):
    return tr(tmp,label,i,"bgra","u1").reshape(H,W,4)[:,:,:3][:,:,::-1].copy()


def motion(exe,family,tmp,files,assets):
    jobs=[]
    for strength in (0.,.3):
        for variant in range(7):
            name=f"T{variant}-"+("filter" if strength else "off")
            cfg=dict(variant=variant,strength=.25 if variant==6 else .5)
            jobs.append(job(name,files,cfg,strength,images=True))
        jobs.append(job("T4quarter-"+("filter" if strength else "off"),files,
                        dict(variant=4,strength=.25),strength,images=True))
    results=run(exe,family,tmp,jobs)
    g=manifest(family)
    stats={}
    gy,gx=np.mgrid[:H,:W]
    for name,frames in results.items():
        control_name="T0-"+name.split("-")[1]
        conditioned=not name.startswith("T0")
        assert frames[0]["out_fnv64"]==results[control_name][0]["out_fnv64"]
        scores={}
        def add(metric,array):
            if array.size:
                scores.setdefault(metric,[]).append(float(np.mean(array)))
        previous=None
        for i,(f,row) in enumerate(zip(files,frames)):
            assert row["npu_calls"]==1
            pixels,ids,dx,ok=scene(i,assets)
            image=rendered(tmp,name,i).astype("f")
            src=pixels[:,:,2::-1].astype("f")
            edit=image-src
            ref=rendered(tmp,control_name,i).astype("f")-src if conditioned else edit
            confidence=tr(tmp,name,i,"confidence").reshape(192,320) if conditioned else np.zeros((192,320))
            valid=(confidence>0).repeat(3,axis=0).repeat(3,axis=1)
            raw=tr(tmp,name,i,"raw","<u2").reshape(192,320,4)
            prob=1/(1+np.exp(-(raw[:,:,3].astype(float)-g["out_zp"])*g["out_scale"]))
            grid_edit=tr(tmp,name,i,"edit").reshape(192,320,3)*255
            if i>0:
                vis=ok[1::3,1::3]
                gx3=grid_edit.shape[1]
                px3=np.arange(gx3)[None,:]+dx[1::3,1::3]/3.
                left=np.clip(np.floor(px3).astype(int),0,gx3-1)
                right=np.minimum(left+1,gx3-1)
                line=np.arange(grid_edit.shape[0])[:,None]
                warped=last_grid[line,left]+(last_grid[line,right]-last_grid[line,left])*(px3-left)[:,:,None]
                add("grid_edit_mae",abs(grid_edit-warped)[vis])
                add("logit_visible",prob[vis])
                add("logit_occluded",prob[~vis])
                add("logit_visibility_brier",(prob-vis.astype(float))**2)
                add("head_rail_fraction",(raw==0)|(raw==65535))
                q=tr(tmp,name,i,"input","<u2")
                add("lift_rail_fraction",(q==0)|(q==65535))
                if conditioned:
                    add("accepted_visible",valid[ok])
                    add("accepted_invalid",valid[~ok])
                    if i in (21,22,24):
                        add("cut_acceptance",valid)
                        if not valid.any():
                            assert np.array_equal(q,tr(tmp,control_name,i,"input","<u2"))
                # Temporal correction error at the known corresponding surface,
                # separately for advancing foreground, background and screen UI.
                before=previous[gy,np.clip(gx+dx,0,W-1)]
                change=np.abs(before-edit)
                for j,key in enumerate(("background","foreground","hud")):
                    add(key+"_mae",change[ok&(ids==j)])
                if i in (1,2,3): add("static_mae",change)
                if i not in (21,22,24):
                    reveal=(~ok)&(gx+dx<W)&(gx+dx>=0)
                    add("revealed_delta_from_control",abs(edit-ref)[reveal])
                    add("trailing_projection",np.maximum(0,(edit-ref)*np.sign(previous-ref))[reveal])
                else:
                    add("cut_delta_from_control",abs(edit-ref))
                if i in (22,23,25,26): add("recovery_delta",abs(edit-ref))
                add("shadows",change[ok&(src.mean(axis=2)<65)])
                add("highlights",change[ok&(src.mean(axis=2)>180)])
            add("signed_edit",edit)
            add("magnitude",abs(edit))
            add("detail",abs(np.diff(edit,axis=1)))
            add("render_detail",abs(np.diff(image,axis=1)))
            if i>0 and i not in (21,22,24):
                # Positive means the previous screen-space correction fits better
                # than T0 at the current location. Diagnostic, not ground truth.
                moving=ok&(dx!=0)
                add("lag_proxy", (abs(edit-ref)-abs(edit-last_control))[moving])
                add("crawl",abs(np.diff(edit-before,axis=1))[ok[:,1:]&ok[:,:-1]])
            last_control=ref
            add("mae_from_control",abs(edit-ref))
            previous=edit
            last_grid=grid_edit
        values={k:statistics.mean(v) for k,v in scores.items()}
        values["median_qnn"]=statistics.median(f["qnn_ms"] for f in frames[4:])
        values["host_ms"]=statistics.median(f["input_and_bridge_ms"]+f["decode_and_history_ms"]
                                              for f in frames[4:])
        if conditioned:
            costs=[f["neural_history"][0] for f in frames[4:] if f["neural_history"][0]["active"]]
            for field in ("motion_ms","sample_ms","publish_ms","lift_ms","mean_confidence"):
                if costs:values[field]=statistics.median(f[field] for f in costs)
        stats[name]=values
        print(family,name,*(round(values[k],3) for k in ("background_mae","foreground_mae","magnitude","detail")),flush=True)
    save(HOME/f"{family}-motion.json",stats)
    visualize(tmp,family,len(files))


def visualize(tmp,family,count):
    import shutil
    ffmpeg=shutil.which("ffmpeg") or str(ROOT/"tooling/recorded_video/ffmpeg.exe")
    if not Path(ffmpeg).is_file():
        raise RuntimeError("FFmpeg needed for synthetic comparisons")
    from PIL import ImageFont
    try:
        font=ImageFont.truetype("segoeuib.ttf",19)
    except OSError:
        font=ImageFont.load_default()
    def label(draw,x,y,s,color="#e0edf7"):
        draw.text((x,y),s,font=font,fill=color)
    # Synthetic sources only. No camera captures, audio or embedded metadata.
    assets=textures()
    gy,gx=np.mgrid[:H,:W]
    for mode in ("T4","T6"):
        previous=np.zeros((H,W,3),dtype='f')
        name=mode+"-filter"
        path=HOME/f"{family}-{mode}.mp4"
        cmd=[ffmpeg,"-loglevel","error","-y","-f","rawvideo","-pix_fmt","rgb24","-s","1440x936",
             "-r","8","-i","pipe:0","-an","-map_metadata","-1","-c:v","libx264","-threads","4",
             "-crf","14","-pix_fmt","yuv420p","-movflags","+faststart",str(path)]
        with subprocess.Popen(cmd,stdin=subprocess.PIPE) as proc:
            for i in range(count):
                canvas=Image.new("RGB",(1440,936),"#101925")
                draw=ImageDraw.Draw(canvas)
                a=rendered(tmp,"T0-filter",i)
                b=rendered(tmp,name,i)
                label(draw,16,9,"HEXEN    /    PRESET "+family.upper()+"    /    T0     Current RGB")
                label(draw,738,9,f"{mode}     Neural history     /     Output filter 0.30     /     Frame {i+1:02d}","#63e7c1")
                for x,im in [(0,a),(720,b)]:
                    canvas.paste(Image.fromarray(im).resize((720,432),Image.Resampling.LANCZOS),(x,42))
                    clip=Image.fromarray(im[184:302,190:550]).resize((720,236),Image.Resampling.NEAREST)
                    canvas.paste(clip,(x,478))
                conf=tr(tmp,name,i,"confidence").reshape(192,320)
                flow=tr(tmp,name,i,"flow").reshape(12,20,3)
                _,_,dx,visible=scene(i,assets)
                diff=b.astype("f")-a
                temporal=diff-previous[gy,np.clip(gx+dx,0,W-1)]
                temporal[~visible]=0
                previous=diff
                delta=np.clip(128+10*temporal,0,255).astype("uint8")
                heat=np.stack([24+24*conf,35+203*conf,55+135*conf],axis=2).astype('uint8')
                label(draw,16,724,"Signed temporal difference   ×10")
                label(draw,498,724,"History confidence")
                label(draw,978,724,"Current → previous")
                canvas.paste(Image.fromarray(delta).resize((480,175)),(0,759))
                canvas.paste(Image.fromarray(heat).resize((480,175)),(480,759))
                canvas.paste(Image.fromarray(b//3).resize((480,175)),(960,759))
                for j,row in enumerate(flow):
                    for k,(dx,dy,v) in enumerate(row):
                        if v:
                            u,z=972+24*k,766+14*j
                            draw.line((u,z,u+dx*2.5,z+dy*2.5),fill="#69f9cf",width=2)
                            draw.ellipse((u-1,z-1,u+1,z+1),fill="#ffce74")
                draw.line((719,42,719,714),fill="#56cde6")
                if i in (8,17,24):canvas.save(HOME/f"{family}-{mode}-{i}.png")
                proc.stdin.write(canvas.tobytes())
            proc.stdin.close()
            if proc.wait():raise RuntimeError("Video encoding failed")


def stability(exe,family,tmp,files):
    # Force every evaluation for this test. The live player separately suppresses stills.
    counts=320
    probes=set(range(12))|{30,60,90,119,120,121,122,124,128,135,150,180,200,240,270,*range(300,320)}
    jobs=[]
    for name,cfg in [("reset",{}),("half",dict(variant=4)),("low",dict(variant=6,strength=.25)),
                     ("held",dict(variant=4,hold_static=True)),("fault",dict(variant=4,fault=4,fault_frame=121))]:
        j=job(name,[files[0]]*counts,cfg)
        for i,f in enumerate(j["frames"]):
            if i not in probes:
                del f["trace"]
        jobs.append(j)
    report=run(exe,family,tmp,jobs)
    table={}
    for k,rows in report.items():
        assert len(rows)==counts and all(r["npu_calls"]==1 for r in rows)
        if k in ("held","reset"):
            assert all(r["out_fnv64"]==report["reset"][0]["out_fnv64"] for r in rows)
        rgb=lambda i:tr(tmp,k,i,"edit").reshape(192,320,3)*255
        initial=rgb(0)
        tail=np.stack([rgb(i) for i in range(300,320)])
        table[k]=dict(last_unique=len({r["out_fnv64"] for r in rows[-100:]}),
            temporal_mae=np.abs(np.diff(tail,axis=0)).mean(),period2=np.abs(tail[2:]-tail[:-2]).mean(),
            mean_shift=(tail[-1]-initial).mean(axis=(0,1)).tolist(),
            tail_variance=tail.var(axis=0).mean(),detail_ratio=abs(np.diff(tail,axis=2)).mean()/max(1e-9,abs(np.diff(initial,axis=1)).mean()),
            final_delta=np.abs(tail[-1]-initial).mean(),peak=np.max(np.abs(tail-initial)),
            evolution={str(i):np.abs(rgb(i)-initial).mean() for i in sorted(probes)})
        if k=="fault":
            table[k]["distance_to_clean"]={str(i):np.abs(rgb(i)-tr(tmp,"half",i,"edit").reshape(192,320,3)*255).mean()
                                           for i in sorted(probes) if i>=119}
    save(HOME/f"{family}-stability.json",table)
    print(family,"stability",[(k,t["last_unique"],round(float(t["temporal_mae"]),3)) for k,t in table.items()],flush=True)


def matrix(exe,family,tmp,files,alternate=None,baseline=None):
    # Never write a pixel of the user's own sources. Only hashes and costs survive.
    sources=[files[0],files[0],files[4],files[6],files[7],files[0]]
    jobs=[]
    home=alternate or control.bundle(family)
    presets=json.loads((home/"unified_manifest.json").read_bytes())["presets"]
    cases=[(r["id"],{}) for r in presets if not r.get("tile_ref")]
    cases.extend([("1x_512",dict(enabled=True,single="320")),
                  ("2x_384_512",dict(enabled=True,pair="first")),
                  ("2x_512",dict(enabled=True,pair="balanced")),
                  ("2x_512",dict(enabled=True,pair="both"))])
    for i,(preset,focus) in enumerate(cases):
        for label,cfg in [("t0",{}),("off",dict(variant=4,strength=0)),("on",dict(variant=4)),
                          ("stale",dict(variant=4,max_age=2)),("clear",dict(variant=4))]:
            j=job(f"{i}-{label}",sources,cfg,.3,preset,trace=False)
            j["foveation"]=focus
            if label=="clear":
                for f in j["frames"]: f["history_reset"]=True
            jobs.append(j)
    results=run(exe,family,tmp,jobs,bundle=home)
    if baseline:
        old=run(baseline,family,tmp,jobs[::5],bundle=home)
    summary=[]
    for i,(preset,focus) in enumerate(cases):
        hashes=lambda arm:[f["out_fnv64"] for f in results[f"{i}-{arm}"]]
        assert hashes("t0")==hashes("off")==hashes("stale")==hashes("clear"),(family,preset,focus)
        if baseline:
            assert hashes("t0")==[r["out_fnv64"] for r in old[f"{i}-t0"]]
        assert hashes("t0")[0]==hashes("on")[0]
        rows=results[f"{i}-on"]
        count=2 if preset.startswith("2x") else 1
        for j,row in enumerate(rows):
            assert row["npu_calls"]==count and len(row["neural_history"])==count
            for hp in row["neural_history"]:
                assert hp["source_id"]==j+1 and hp["prior_id"]==j
        assert all(any(r["neural_history"][leg]["active"] for r in rows) for leg in range(count))
        def host(frame):
            return frame["input_and_bridge_ms"]+frame["decode_and_history_ms"]
        summary.append(dict(preset=preset,foveation=focus,passes=count,
            host_delta_ms=statistics.median(host(a)-host(b) for a,b in zip(rows[2:],results[f"{i}-t0"][2:])),
            active=[sum(row["neural_history"][leg]["active"] for row in rows) for leg in range(count)],
            changed=sum(
            a!=b for a,b in zip(hashes("on"),hashes("t0")))))
    save(HOME/(family+("-partitioned" if alternate else "")+"-matrix.json"),summary)
    print(family,"parity and pass ownership",len(summary),"cases",flush=True)


def gameplay(exe,family,tmp,listing):
    from scripts.fidelity_player import split, validate_split
    if listing is None: raise ValueError("Supply the private frame list")
    data=split(listing)
    validate_split(data)
    jobs=[]
    for phase in ("calibration","validation","final"):
        for scene_id,seq in data[phase].items():
            for t in (0,2,3,4,5,6):
                jobs.append(job(f"{phase}-{scene_id}-T{t}",seq,
                                dict(variant=t,strength=.25 if t==6 else .5),.3,"1x_384",scratch=tmp))
    rows=run(exe,family,tmp,jobs,(2880,1800))
    report=[]
    for spec in jobs:
        name=spec["name"]
        group=rows[name]
        control_name=name[:-1]+"0"
        assert group[0]["out_fnv64"]==rows[control_name][0]["out_fnv64"]
        for i,r in enumerate(group):
            assert r["npu_calls"]==1
            edit=tr(tmp,name,i,"edit").reshape(224,384,3)*255
            ref=tr(tmp,control_name,i,"edit").reshape(224,384,3)*255
            q=tr(tmp,name,i,"input","<u2")
            hp=(r.get("neural_history") or [{}])[0]
            report.append(dict(scene=name.rsplit("-",1)[0],mode=name[-2:],frame=i,
                conditioning=hp.get("mean_confidence",0),lift_rails=np.mean((q==0)|(q==65535)),
                qnn=r["qnn_ms"],mae=abs(edit-ref).mean(),detail=abs(np.diff(edit,axis=1)).mean(),
                magnitude=abs(edit).mean(),bias=edit.mean(),hash=r["out_fnv64"]))
    save(HOME/f"{family}-private-metrics.json",report)
    print(family,"local source frames measured",len(report),flush=True)


def taps(exe,family,tmp,files):
    from scripts import fidelity_taps
    # Use pre-existing private taps. Tensor publication may change the compiler schedule.
    d,=(control.HOME/"taps"/(family+"384")).glob("*/tap")
    g=fidelity_taps.graph.Graph(d/"graphs/g_384")
    inp,=[t[0] for t in g.ts if t[1]=="1"]
    outputs=[t for t in g.ts if t[1]=="2"]
    last="b70_end" if family=="a" else "b30_end"
    arms=["reset","neural","tint"]
    jobs=[job(n,files[:3],cfg,preset="1x_384") for n,cfg in zip(arms,[{},dict(variant=4),dict(variant=4,fault=2)])]
    with control.device():
        run(exe,family,tmp,jobs)
    ios=[{"in":{inp:f"{arm}-2.input"},"out":{t[0]:arm+"-"+t[0]+".out" for t in outputs}} for arm in arms]
    fidelity_taps.replay(d,"g_384",tmp,ios)
    metrics={}
    for t in outputs:
        name=t[0]
        dtype="<u2" if t[2]=="16" else "u1"
        a,b,c=[np.fromfile(tmp/(s+"-"+name+".out"),dtype) for s in arms]
        assert a.size==b.size==c.size and a.size>0
        metrics[name]={}
        for label,other in [("neural",b),("tint",c)]:
            metrics[name][label]=dict(changed=np.mean(a!=other),
                 mae=abs(a.astype("f")-other.astype("f")).mean()*float(t[4]),
                 rail=np.mean((other==0)|(other==np.iinfo(dtype).max)))
        metrics[name]["reset_rail"]=np.mean((a==0)|(a==np.iinfo(dtype).max))
    parity={s:control.q.digest(tmp/(s+"-"+last+".out"))==control.q.digest(tmp/(s+"-2.raw")) for s in arms}
    save(HOME/f"{family}-taps.json",dict(matches_clean=parity,tensors=metrics))
    print(family,"tapped vs clean",parity,flush=True)


def motion_report():
    """Summarize both output-filter controls from local lab results."""
    lines=["# Motion and detail · signed V81 replay","",
        "Each row covers the same 32 synthetic frames. T4quarter and T6 use 25% input strength. "
        "All other active modes use 50%. The output filter is either off or 0.30. "
        "Error units are RGB levels on a 0–255 scale. Smaller temporal error alone does not establish higher quality.","",
        "Grid measures the edit before display composition. Wall, cloth, HUD and shadows/highlights "
        "use the displayed correction at known correspondences. Detail measures its horizontal gradient. "
        "Reveal is the departure from the matching T0 at newly visible in-frame locations. "
        "Trailing is the component in the previous screen-space direction. "
        "Acceptance fractions use known visibility, averaged over frames with samples.",""]
    for family in "ab":
        rows=json.loads((HOME/f"{family}-motion.json").read_bytes())
        lines.extend([f"## Preset {family.upper()}","",
            f"[T4 comparison]({family}-T4.mp4) · [T6 comparison]({family}-T6.mp4)",""])
        for heading,fields in [
            ("Motion and strength",dict(Grid="grid_edit_mae",Wall="background_mae",Cloth="foreground_mae",
                HUD="hud_mae",Dark="shadows",Bright="highlights",Crawl="crawl",Magnitude="magnitude",
                Signed="signed_edit",Detail="detail",Rendered="render_detail")),
            ("Visibility and persistence",dict(Visible="accepted_visible",Invalid="accepted_invalid",
                Cut="cut_acceptance",Reveal="revealed_delta_from_control",Trailing="trailing_projection",
                Recovery="recovery_delta",Lag="lag_proxy",Brier="logit_visibility_brier",
                Still="static_mae")),
            ("Median stage time in ms",dict(Motion="motion_ms",Mix="sample_ms",Lift="lift_ms",
                Store="publish_ms",Host="host_ms",QNN="median_qnn"))]:
            lines.extend(["### "+heading,"","| Mode | "+" | ".join(fields)+" |",
                          "|---|"+"---:|"*len(fields)])
            for label,r in rows.items():
                cells=[format(r[k],".4f") if k in r else "—" for k in fields.values()]
                lines.append("| "+label+" | "+" | ".join(cells)+" |")
            lines.append("")
    lines.extend(["Host includes input and decode, excluding QNN and display composition. "
        "Motion, Mix, Lift and Store are reported for accepted computations only. "
        "Mix combines confidence with sampling. The Brier score compares the raw sigmoid to synthetic "
        "visibility. Lag is error against current T0 minus error against previous screen-space T0 on moving surfaces. "
        "Positive values favor the previous correction. All are diagnostic proxies.",""])
    (HOME/"motion.md").write_text("\n".join(lines),encoding="utf8")


def host():
    from scripts.run_universal_overlay import COMPILER
    with tempfile.TemporaryDirectory(dir=HOME) as td:
        path=Path(td)/"cost.exe"
        subprocess.run([COMPILER,"-std=c++17","-O3","-static","-ffp-contract=off","-march=armv8.6-a+fp16",
                        "-Inative","tests/neural_history_cost.cpp","-o",path],cwd=ROOT,check=True)
        data=subprocess.check_output([path],text=True,timeout=60)
        (HOME/"host.csv").write_text(data,encoding="ascii")
        print(data)


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("phase", choices=["report","host","sensitivity","motion","stability","matrix","gameplay","taps"])
    ap.add_argument("--family",choices=["a","b","both"],default="both")
    ap.add_argument("--frames-list",type=Path)
    ap.add_argument("--partitioned",type=Path,help="Optional existing A ladder with five-stage 640")
    ap.add_argument("--baseline",type=Path,help="Optional trusted pre-change local player for T0 checks")
    args=ap.parse_args()
    HOME.mkdir(exist_ok=True,parents=True)
    if args.phase=="report":
        return motion_report()
    if args.phase=="host":
        return host()
    exe=binary()
    from contextlib import nullcontext
    lock=nullcontext() if args.phase=="taps" else control.device()
    with lock, tempfile.TemporaryDirectory(dir=HOME) as td:
        tmp=Path(td)
        images= textures()
        files=[]
        for i in range(32 if args.phase=="motion" else 8):
            f=tmp/f"frame{i}.raw"
            scene(i,images)[0].tofile(f)
            files.append(f)
        for family in ("ba" if args.family=="both" else args.family):
            if args.phase=="sensitivity":
                sensitivity(exe,family,tmp,files)
            elif args.phase=="motion":
                motion(exe,family,tmp,files,images)
            elif args.phase=="stability":
                stability(exe,family,tmp,files)
            elif args.phase=="matrix":
                matrix(exe,family,tmp,files,baseline=args.baseline)
                if family=="a" and args.partitioned:
                    matrix(exe,family,tmp,files,args.partitioned,args.baseline)
            elif args.phase=="taps":
                taps(exe,family,tmp,files)
            else:
                gameplay(exe,family,tmp,args.frames_list)


if __name__=="__main__":
    main()
