"""Build and exercise the r25 Vulkan scRGB predictor. Generated input by default."""
import argparse
import json
import subprocess
import tempfile
import time
from pathlib import Path

import numpy as np
from scripts.vulkan_ext_lab import ROOT, COMPILER, discover_vulkan_include

OUT = ROOT/"results"/"framewarp"
EXE = OUT/"framewarp.exe"
METHODS = {"adaptive":["--adaptive"],"field-single":["--field-single"],"field":["--field"],"hierarchy":["--hierarchy"],"scalar":["--scalar-sad"],"qcom":[],"gather":["--gather"],"patch":["--patch"]}


def build():
    OUT.mkdir(exist_ok=True,parents=True)
    include=discover_vulkan_include()
    if not include:
        raise RuntimeError("Vulkan headers missing")
    compiler=ROOT/"tooling/native_toolchain/vulkan_matrix/glslang.exe"
    for name,defines in (("pyramid",["LUMA","PYRAMID"]),
                         ("single_seeds",["MATCH","FIELD_SEED"]),("seeds",["MATCH","GATHER","FIELD_SEED"]),
                         ("adaptive",["MATCH","GATHER","FIELD","ADAPTIVE"]),
                         ("field",["MATCH","GATHER","FIELD"]),
                         ("regional",["FIELD"]),("bounded",["FIELD","BOUNDED_CUBIC"]),
                         ("coarse",["MATCH","GATHER","COARSE"]),("recenter",["MATCH","GATHER","RECENTER"]),
                         ("wide",["WIDE_FIELD"]),("luma",["LUMA"]),("match",["MATCH"]),("gather",["MATCH","GATHER"]),
                         ("patch",["MATCH","GATHER","CACHE_PATCH"]),
                         ("reference",["MATCH","REFERENCE"]),("resolve",[])):
        subprocess.run([compiler,"-V","--target-env","vulkan1.3",*["-D"+d for d in defines],
                        "--vn","warp_"+name,ROOT/"native/qcom_framewarp.comp",
                        "-o",OUT/f"warp_{name}.hpp"],check=True)
    subprocess.run([COMPILER,"-std=c++17","-O2","-static","-D_WIN32_WINNT=0x0A00",
                    "-DHEXEN_FRAMEWARP","-Inative","-Inative/third_party",f"-I{include}",f"-I{OUT}",
                    "native/vulkan_qcom_ip_probe.cpp","-ldxgi","-o",EXE],check=True)


def predict(frames, lead=.5, method="gather", scale=2, repeats=1, cache=True, seconds=0,rate=0,prior_ratio=1.,cubic=-1,bounded=False):
    """Ordered real RGBA16F frames. prior_ratio is the previous interval divided by the latest."""
    if (frames.ndim!=4 or frames.shape[0]!=3 or frames.shape[3]!=4 or frames.dtype!=np.float16
            or not np.isfinite(frames).all() or not 0<=lead<=1 or method not in METHODS
            or (bounded and cubic!=0) or cubic not in range(-1,4) or (cubic>=0 and method not in ("field","adaptive"))
            or not .5<=prior_ratio<=2 or (prior_ratio!=1 and scale!=2)
            or (method in ("field","adaptive","field-single","hierarchy") and scale!=2) or scale not in (2,4) or not all(96<=d<=4096 for d in frames.shape[1:3])):
        raise ValueError("Check RGBA16F triplet, lead in [0,1] and interval ratio in [0.5,2] (scale 4 requires equal intervals)")
    _,h,w,_=frames.shape
    with tempfile.TemporaryDirectory(dir=OUT) as tmp:
        src=Path(tmp)/"input.raw"
        dst=Path(tmp)/"result.raw"
        frames.tofile(src)
        cmd=[EXE,"--width",str(w),"--height",str(h),"--lead",str(lead),"--scale",str(scale),
             "--prior-ratio",str(prior_ratio),"--input",src,"--result",dst,"--repeats",str(repeats),*METHODS[method]]
        if cache:
            cmd.append("--cache")
        if bounded:
            cmd.append("--bounded")
        if cubic>=0:
            cmd.extend(["--cubic",str(cubic)])
        if rate:
            cmd.extend(["--rate",str(rate)])
        if seconds:
            cmd.extend(["--search-seconds",str(seconds)])
        start=time.time_ns()//1_000_000
        stats=json.loads(subprocess.check_output(cmd,timeout=seconds+65))
        stats["wall_ms"]=[start,time.time_ns()//1_000_000]
        if (stats.get("bounded",False)!=bounded or stats.get("cubic",-1)!=cubic or stats["size"]!=[w,h] or stats["method"]!=method or stats["cache"]!=cache
                or stats["scale"]!=scale or stats["gpu"]["p50"]<=0):
            raise RuntimeError("Wrong device path or invalid timing")
        result=np.fromfile(dst,dtype="<f2").reshape(h,w,4)
        if not np.isfinite(result).all() or not np.array_equal(result[...,3],frames[-1,...,3]):
            raise RuntimeError("Invalid scRGB output or alpha change")
        return result,stats


def scene(name,w=640,h=360):
    """Ground truth is generated independently and never uploaded as input."""
    rng=np.random.default_rng(25)
    y,x=np.indices((h,w),dtype=np.int32)
    pattern=rng.random((h,w),dtype=np.float32)*.18
    pattern+=.6*rng.random(((h+6)//7,(w+6)//7),dtype=np.float32)[y//7,x//7]
    pattern+=.55*((x//15+y//19)%2)
    if name=="repeat":
        pattern=(x%8<4).astype(np.float32)
    base=np.empty((h,w,4),dtype=np.float16)
    base[...,0]=pattern*2.9-.1
    base[...,1]=pattern
    base[...,2]=.25*pattern+.05
    base[...,3]=1
    step={"static":(0,0),"fractional":(3,1),"negative":(-6,4),"fast":(12,-8),
          "subpixel":(3.5,1.5),"slow":(.5,0),"reverse-half":(-3.5,-1.5),
          "repeat":(2,0),"vertical":(0,4)}.get(name,(4,-4))
    def sample(t):
        if name=="cut" and t>=0:
            return np.flip(base,axis=1).copy()
        if name=="stop" and t>0:
            t=0
        if name=="reverse" and t>0:
            t=-t
        if name=="observed-stop" and t>=0:
            t=-1
        dx,dy=step[0]*t,step[1]*t
        frame=np.roll(base,(int(np.floor(dy)),int(np.floor(dx))),axis=(0,1))
        for axis,f in enumerate((dy%1,dx%1)):
            if f:
                frame=(frame.astype("f")*(1-f)+np.roll(frame,1,axis).astype("f")*f).astype("e")
        if name=="occlusion":
            a=w//3-int(t*4)
            frame[h//4:3*h//4,a:a+w//4]=base[h//4:3*h//4,:w//4]
            frame[h//4:3*h//4,a:a+w//4,0]=.2
        if name=="hud":
            frame[35:41,50:270]=[3,.2,1,1]
        return frame
    return np.stack([sample(t) for t in (-2,-1,0)]),sample(.5)


def error(image,target):
    return float(np.abs(image[...,:3].astype("f")-target[...,:3]).mean())


def regional_scene(kind,w=1280,h=720):
    """Analytic HDR motion with a fixed HUD. The future is never sent to the GPU."""
    y,x=np.indices((h,w),dtype=np.float32)
    def sample(t):
        u,v=x-w*.5,y-h*.5
        if kind=="rotation":
            a=.009*t
            u,v=np.cos(a)*u+np.sin(a)*v-14.5*t,-np.sin(a)*u+np.cos(a)*v
        elif kind=="parallax":
            u=u-np.where(y<h*.5,12.5,27.25)*t
            v=v-.5*t
        elif kind=="fractional":
            u,v=u-13.5*t,v+1.25*t
        elif kind=="small":
            u,v=u-3.5*t,v+.5*t
        elif kind=="reverse":
            u=u+20*t
        else:
            raise ValueError(kind)
        # Nonperiodic fine and coarse detail over a smoothly varying surface.
        light=.65+.24*np.sin(.072*u+.031*v)+.14*np.sin(.193*v-.097*u)
        light+=.07*np.cos(.34*u+.13*v)+.06*np.sin(.44*v-.21*u)+.03*np.sin(.81*u+.84*v)
        light+=.25*((np.floor(u/31)+np.floor(v/43))%2)
        out=np.stack((1.25*light,light,.7*light,np.ones_like(u)),axis=-1).astype(np.float16)
        out[24:84,40:260]=[2.,1.,.2,1.]
        return out
    return np.stack([sample(t) for t in (-2,-1,0)]),sample(.5)


def edge_check(repeats):
    """A half-pixel sample on a sharp HDR edge has a known area average."""
    source=scene("pan",1280,720)[0][-1]
    source[...,0]=np.where(np.arange(1280)%64<32,4.,-.125)
    frames=np.stack([np.roll(source,x,axis=1) for x in (-8,-4,0)])
    truth=.5*(np.roll(source[...,0],1,axis=1)+np.roll(source[...,0],2,axis=1))
    results={}
    for mode,index in (("linear",-1),("catmull_rom",0),("bounded",0)):
        image,s=predict(frames,method="adaptive",lead=.375,repeats=repeats,cubic=index,bounded=mode=="bounded")
        red=image[32:-32,32:-32,0].astype("f")
        excursions=np.maximum(red-4.,-.125-red)
        results[mode]=dict(mae=float(np.abs(red-truth[32:-32,32:-32]).mean()),
                           ringing=int((excursions>.001).sum()),peak=float(max(0,excursions.max())),
                           resolve_ms=s["resolve"]["p50"])
    return results


def cubic_check(repeats):
    """Keep the motion decision fixed and change only final HDR resampling."""
    results={}
    for kind in ("rotation","fractional","parallax","small","reverse","static","cut","occlusion","hud"):
        frames,target=(scene(kind) if kind in ("static","cut","occlusion","hud") else regional_scene(kind))
        cases={}
        for cubic,name in ((-1,"linear"),(0,"catmull_rom"),(0,"bounded"),(1,"zero_tangent"),(2,"b_spline"),(3,"mitchell")):
            im,s=predict(frames,method="field",cubic=cubic,repeats=repeats,bounded=name=="bounded")
            if kind in ("static","cut") and not np.array_equal(im,frames[-1]):
                raise RuntimeError("Unexpected cubic motion on "+kind)
            if frames.shape[2]==1280 and not np.array_equal(im[24:84,40:260],frames[-1,24:84,40:260]):
                raise RuntimeError("Cubic sampling changed stationary UI")
            cases[name]=dict(mae=error(im,target),resolve_ms=s["resolve"]["p50"],gpu_ms=s["gpu"]["p50"])
        results[kind]=cases
    results["hdr_edge"]=edge_check(repeats)
    return results


def qualify_field():
    results={}
    for kind in ("fractional","rotation","parallax","small","reverse","static","cut","occlusion","hud"):
        frames,target=(regional_scene(kind) if kind in ("fractional","rotation","parallax","small","reverse")
                       else scene(kind))
        def error(im):
            return float(np.mean(np.abs(im[...,:3].astype(np.float32)-target[...,:3])))
        row={"hold":error(frames[-1])}
        reference,_=predict(frames,method="field-single")
        for method in ("gather","field","adaptive"):
            im,stats=predict(frames,method=method)
            if method in ("field","adaptive") and not np.array_equal(reference.view("u2"),im.view("u2")):
                raise RuntimeError(method+" changed reference output on "+kind)
            row[method]=error(im)
            if kind in ("static","cut") and not np.array_equal(im,frames[-1]):
                raise RuntimeError("Unexpected change on "+kind)
            if frames.shape[2]==1280 and not np.array_equal(im[24:84,40:260],frames[-1,24:84,40:260]):
                raise RuntimeError("Static overlay changed on "+kind)
        results[kind]=row
    return results


def qualify_hierarchy():
    """Two searches, identical past frames. Only the lab resolves the wide field."""
    results={}
    def compare(name,frames,target,ratio=1.,guard=None):
        base=frames[-1]
        normal,_=predict(frames,prior_ratio=ratio)
        wide,_=predict(frames,method="hierarchy",prior_ratio=ratio)
        held=error(base,target)
        results[name]=dict(hold=held,normal=error(normal,target),wide=error(wide,target),
                           changed=error(normal,wide))
        if guard is not None and not np.array_equal(wide[guard],base[guard]):
            raise RuntimeError("Hierarchy changed protected pixels on "+name)
        if error(wide,target)>error(normal,target)+.0001:
            raise RuntimeError("Hierarchy error regression on "+name)
        return wide

    for name in ("static","cut","repeat","observed-stop","occlusion","hud","fractional","slow",
                 "subpixel","vertical","negative","pan","fast"):
        frames,target=scene(name,643,369)
        protected=np.s_[:] if name in ("static","cut","repeat","observed-stop") else (
            np.s_[35:41,50:270] if name=="hud" else None)
        compare(name,frames,target,guard=protected)
    base=scene("pan",643,369)[0][-1]
    for prior,step in [(x,x) for x in (8,9,10,11,12,13,14,15,16,18)]+[(6,12),(18,12),(-18,-12),(24,12)]:
        frames=np.stack([np.roll(base,x,1) for x in (-prior-step,-step,0)])
        target=np.roll(base,step//2,1)
        if step%2:
            target=((target.astype("f")+np.roll(target,1,1).astype("f"))*.5).astype("e")
        name=f"step-{prior}-{step}"
        wide=compare(name,frames,target,prior/step)
        if abs(step)<=16 and error(wide,target)>.1*error(base,target):
            raise RuntimeError("Hierarchy missed generated pan "+name)
        if step==12 and prior==12:
            if not np.array_equal(wide,predict(frames,method="hierarchy",cache=False)[0]):
                raise RuntimeError("Hierarchy guide reuse disagreement")
            if not np.array_equal(base,predict(frames,method="hierarchy",lead=0)[0]):
                raise RuntimeError("Hierarchy changed zero lead")
            frames[:,35:41,50:270]=[3,.2,1,1]
            target[35:41,50:270]=[3,.2,1,1]
            compare("wide-hud",frames,target,guard=np.s_[35:41,50:270])
    return results


def pan_range():
    """Compare equal-interval pan reach with the existing two guide scales."""
    base=scene("pan")[0][-1]
    interior=np.s_[32:-32,32:-32,:]
    rows=[]
    for dx in (2,4,5,6,8,9,10,12,14,16,18):
        frames=np.stack([np.roll(base,t*dx,axis=1) for t in (-2,-1,0)])
        target=np.roll(base,dx//2,axis=1)
        if dx%2:
            target=((target.astype("f")+np.roll(target,1,axis=1).astype("f"))*.5).astype("e")
        hold=error(base[interior],target[interior])
        for scale in (2,4):
            image,_=predict(frames,scale=scale)
            delta=np.max(np.abs(image[interior][...,:3].astype("f")-base[interior][...,:3].astype("f")),axis=2)
            rows.append(dict(step_px=dx,scale=scale,hold_mae=hold,
                             predicted_mae=error(image[interior],target[interior]),
                             changed_pct=float(100*np.mean(delta>.002))))
    return rows


def stream_file(src,dst,w,h,lead=.5,method="gather",scale=2,cache=True):
    """One prediction per fresh triplet, oldest first. Write only to a new file."""
    if (not 96<=w<=4096 or not 96<=h<=4096 or not 0<=lead<=1 or method not in METHODS
            or (method in ("field","adaptive","field-single","hierarchy") and scale!=2)
            or scale not in (2,4) or dst.exists()):
        raise ValueError("Check dimensions, lead, method, scale and unused output path")
    count,extra=divmod(src.stat().st_size,w*h*8)
    if count<3 or extra:
        raise ValueError("Expected at least three complete RGBA16F frames")
    with src.open("rb") as f:
        for _ in range(count):
            page=np.fromfile(f,dtype="<f2",count=w*h*4)
            if page.size!=w*h*4 or not np.isfinite(page).all():
                raise ValueError("Invalid input frame")
    with tempfile.TemporaryDirectory(dir=OUT) as tmp:
        raw=Path(tmp)/"stream.raw"
        cmd=[EXE,"--stream","--width",str(w),"--height",str(h),"--lead",str(lead),
             "--scale",str(scale),"--input",src,"--result",raw,*METHODS[method]]
        if cache:
            cmd.append("--cache")
        s=json.loads(subprocess.check_output(cmd,timeout=60+count))
        if (not s["stream"] or s["real_inputs"]!=count or s["gpu"]["n"]!=count-2
                or raw.stat().st_size!=(count-2)*w*h*8):
            raise RuntimeError("Incomplete sequence")
        with raw.open("rb") as f,dst.open("xb") as output:
            for _ in range(count-2):
                page=np.fromfile(f,dtype="<f2",count=w*h*4)
                if not np.isfinite(page).all():
                    raise RuntimeError("Non-finite prediction")
                page.tofile(output)
        return s


def qualify():
    scores={}
    for name in ("pan","negative","vertical","fractional","subpixel","slow","reverse-half",
                 "fast","occlusion","hud","static",
                 "repeat","cut","observed-stop","stop","reverse"):
        frames,target=scene(name)
        hold=error(frames[-1],target)
        image,stats=predict(frames)
        patched,_=predict(frames,method="patch")
        if not np.array_equal(patched.view("u2"),image.view("u2")):
            raise RuntimeError("Cached search patch mismatch on "+name)
        reference,_=predict(frames,method="scalar",cache=False)
        cold,_=predict(frames,cache=False)
        if not np.array_equal(image,cold):
            raise RuntimeError("Cached guide mismatch: "+name)
        if name in ("static","repeat","cut","observed-stop") and not np.array_equal(image,frames[-1]):
            raise RuntimeError("Unsafe motion on "+name)
        if name=="hud" and not np.array_equal(image[35:41,50:270],frames[-1,35:41,50:270]):
            raise RuntimeError("Static HUD moved")
        if name=="pan" and not np.array_equal(predict(frames,lead=0)[0],frames[-1]):
            raise RuntimeError("Zero lead changed the source")
        mae=error(image,target)
        if name in ("pan","negative","vertical","fractional","occlusion","hud",
                    "subpixel","slow","reverse-half") and mae>.2*hold:
            raise RuntimeError("Insufficient prediction gain on "+name)
        if error(image,reference)>.0001:
            raise RuntimeError("Hardware and scalar disagree on "+name)
        scores[name]=dict(hold=hold,warp=mae,scalar=error(reference,target),
                          scalar_delta=error(image,reference),gpu_ms=stats["gpu"]["p50"])
        print(name,*(round(v,6) for v in scores[name].values()),flush=True)
    base=scene("static")[0][0]
    for prior,current,future in ((2,4,1),(6,4,3),(4,6,2),(-8,-4,-2),(3,4,2)):
        frames=np.stack([np.roll(base,dx,axis=1) for dx in (-prior-current,-current,0)])
        target=np.roll(base,future,axis=1)
        kwargs=dict(prior_ratio=prior/current,lead=future/current)
        image,stats=predict(frames,**kwargs)
        patched,_=predict(frames,method="patch",**kwargs)
        if not np.array_equal(patched.view("u2"),image.view("u2")):
            raise RuntimeError("Cached search patch mismatch at uneven cadence")
        reference,_=predict(frames,method="scalar",cache=False,**kwargs)
        hold=error(base,target)
        name=f"variable-{prior}-{current}-{future}"
        mae=error(image,target)
        scores[name]=dict(hold=hold,warp=mae,scalar_delta=error(image,reference))
        print(name,scores[name],flush=True)
        if mae>.2*hold or error(image,reference)>.0001 or abs(stats["prior_ratio"]-prior/current)>1e-6:
            raise RuntimeError("Uneven interval mismatch on "+name)
    frames,target=scene("fast",643,369)
    wide,_=predict(frames,scale=4)
    if not np.array_equal(predict(frames,method="patch",scale=4)[0].view("u2"),wide.view("u2")):
        raise RuntimeError("Cached search patch mismatch at wide radius")
    scores["wide"]=dict(hold=error(frames[-1],target),warp=error(wide,target))
    if scores["wide"]["warp"]>.1*scores["wide"]["hold"]:
        raise RuntimeError("Wide search failed")
    # Two wraps, with changing content, borders, a cut and a change of direction.
    sequence=np.concatenate([scene(key,643,369)[0] for key in ("pan","cut","negative")])
    with tempfile.TemporaryDirectory(dir=OUT) as tmp:
        src,dst=Path(tmp)/"source.raw",Path(tmp)/"warp.raw"
        sequence.tofile(src)
        scores["stream"]=stream_file(src,dst,643,369)
        outputs=np.fromfile(dst,dtype="<f2").reshape(-1,369,643,4)
        for index,output in enumerate(outputs):
            if not np.array_equal(output,predict(sequence[index:index+3],cache=False)[0]):
                raise RuntimeError(f"Stale or incorrect history at prediction {index}")
    return scores


def measure_energy(samples, stats):
    from scripts.benchmark_sustained_session import window_power
    start,end=stats["loop_ms"]
    points=[s["ts"] for s in samples if start+1000<=s["ts"]<=end-1000
            and {"SOC","GPU"}<=s["power_mw"].keys()]
    if (len(points)<4 or points[-1]-points[0]<end-start-4400
            or any(b-a>1600 for a,b in zip(points,points[1:]))):
        raise RuntimeError("Insufficient power coverage")
    rails=window_power(samples,(points[0],points[-1]))
    rate=stats["gpu"]["n"]/stats["seconds"]
    return dict(interval_ms=[points[0],points[-1]], samples=len(points), rate=rate,
                **{k:dict(watts=rails[k]["mean_w"],mj=1000*rails[k]["mean_w"]/rate)
                   for k in ("SOC","GPU")})


def benchmark(out, seconds=0, repeats=100, rate=0, field=False):
    """One resident input triplet. Include queue turnaround in throughput."""
    from scripts.pace_game import power_samples
    rows=[]
    frames,target=regional_scene("rotation",2880,1800) if field else scene("pan",2880,1800)
    ref=None
    with power_samples(out,bool(seconds)) as sampler:
        order=[("scalar",True),("qcom",True),("gather",False),("gather",True)]
        if rate:
            order=[order[0],order[-1]]
        if field:
            order=[("field-single",True),("field",True)]
        for method,cache in order+order[::-1]:
            image,s=predict(frames,method=method,cache=cache,repeats=repeats,seconds=seconds,rate=rate)
            s["mae"]=error(image,target)
            if ref is None:
                ref=image
            s["delta"]=error(image,ref)
            if field and not np.array_equal(image.view("u2"),ref.view("u2")):
                raise RuntimeError("Regional gather changed output")
            if not field and (s["mae"]>.01 or s["delta"]>.0001):
                raise RuntimeError("Unexpected pan prediction error")
            if seconds:
                s["energy"]=measure_energy(sampler.snapshot_samples(),s)
            rows.append(s)
            print(method,cache,*(round(s[k]["p50"],4) for k in ("luma","match","resolve","gpu")),
                  s.get("energy",{}),flush=True)
            (out/"runs.json").write_text(json.dumps(rows,indent=2),encoding="utf-8")
    return rows


def benchmark_patch(repeats):
    """ABBA on resident inputs isolates reuse inside the fine search."""
    rows=[]
    for name in ("pan","fractional","grain","cut","subpixel","occlusion"):
        frames,_=scene("fractional" if name=="grain" else name,2880,1800)
        if name=="grain":
            rng=np.random.default_rng(31)
            for frame in frames:
                frame[:,:,:3]+=rng.normal(0,.015,frame[:,:,:3].shape).astype(np.float16)
        reference=None
        for method in ("gather","patch","patch","gather"):
            image,stats=predict(frames,method=method,repeats=repeats)
            if reference is None:
                reference=image
            if not np.array_equal(reference.view("u2"),image.view("u2")):
                raise RuntimeError("Patch output differs on "+name)
            rows.append(dict(scene=name,**stats))
            print(name,method,stats["match"]["p50"],stats["gpu"]["p50"],flush=True)
    return rows


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--no-build",action="store_true")
    group=parser.add_mutually_exclusive_group()
    group.add_argument("--check-only",action="store_true")
    group.add_argument("--cubic-check",action="store_true",help="Sweep QCOM cubic filters on generated scRGB")
    group.add_argument("--field-check",action="store_true",help="Compare regional motion with the standard matcher on generated scenes")
    group.add_argument("--hierarchy-check",action="store_true",help="Compare the recentered and normal matchers on generated HDR frames")
    group.add_argument("--pan-range",action="store_true",help="Measure generated horizontal pan reach at both guide scales")
    group.add_argument("--patch-bench",action="store_true",help="Compare cached RGB taps with ordinary gather on six generated scenes")
    group.add_argument("--input",type=Path,help="Raw packed little-endian scRGB RGBA16F sequence")
    group.add_argument("--field-bench",action="store_true",help="Compare regional single and gather SAD on a generated rotation")
    parser.add_argument("--seconds",type=int,default=0,help="10 to 30 seconds per arm with power counters")
    parser.add_argument("--rate",type=int,default=0,help="Target updates per second during power tests")
    parser.add_argument("--output",type=Path,help="New raw file of predicted frames only")
    parser.add_argument("--width",type=int)
    parser.add_argument("--height",type=int)
    parser.add_argument("--lead",type=float,default=.5,help="Fraction of an input interval ahead")
    parser.add_argument("--method",choices=METHODS,default="gather")
    parser.add_argument("--scale",type=int,choices=(2,4),default=2)
    parser.add_argument("--repeats",type=int,default=100)
    args=parser.parse_args()
    if args.input and not (args.width and args.height and args.output):
        parser.error("--input requires --width, --height and --output")
    if not args.input and (args.output or args.width or args.height or args.scale!=2
                           or args.method!="gather" or args.lead!=.5):
        parser.error("Sequence options require --input")
    if args.seconds and (args.input or args.check_only or args.field_check or args.cubic_check or args.hierarchy_check
                         or args.pan_range or args.patch_bench):
        parser.error("--seconds requires the default benchmark or --field-bench")
    if (args.seconds and not 10<=args.seconds<=30) or (args.rate and not (args.seconds and 1<=args.rate<=240)):
        parser.error("Use --seconds 10..30 with optional --rate 1..240")
    if not 1<=args.repeats<=10000:
        parser.error("--repeats must be between 1 and 10000")
    if not args.no_build:
        build()
    if args.cubic_check:
        print(json.dumps(cubic_check(args.repeats),indent=2))
        return
    if args.field_check:
        print(json.dumps(qualify_field(),indent=2))
        return
    if args.hierarchy_check:
        print(json.dumps(qualify_hierarchy(),indent=2))
        return
    if args.pan_range:
        print(json.dumps(pan_range(),indent=2))
        return
    if args.input:
        print(json.dumps(stream_file(args.input,args.output,args.width,args.height,args.lead,
                                     args.method,args.scale),indent=2))
        return
    out=OUT/str(time.time_ns())
    out.mkdir(parents=True)
    print(out,flush=True)
    if args.field_bench:
        benchmark(out,args.seconds,args.repeats,args.rate,field=True)
        return
    results=dict(live_qualified=False,quality=qualify())
    if args.patch_bench:
        results["patch"]=benchmark_patch(args.repeats)
    elif not args.check_only:
        results["timings"]=benchmark(out,args.seconds,args.repeats,args.rate)
        for key,scale in (("fractional",2),("subpixel",2),("slow",2),("fast",4),("cut",2)):
            frames,target=scene(key,2880,1800)
            image,s=predict(frames,scale=scale,repeats=args.repeats)
            s.update(hold=error(frames[-1],target),warp=error(image,target))
            results[key]=s
    (out/"summary.json").write_text(json.dumps(results,indent=2),encoding="utf-8")


if __name__=="__main__":
    main()
