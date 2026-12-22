"""Versioned numerical gates. No game data or QNN runtime needed for the controls."""
import math

import numpy as np

METRIC_VERSION = 2
POLICY_VERSION = 3
FLOOR = 1.0  # RMS RGB level, measured in 8-bit units
LIMITS = {"near": dict(psnr=50.,mae=.30,relative=.02,temporal=.25),
          "experimental": dict(psnr=45.,mae=.80,relative=.05,temporal=.50)}
PAIRED_LIMITS = dict(max_mae_regression=0.10, max_rms_regression=0.15, max_temporal=LIMITS["experimental"]["temporal"])
FP32_REFERENCE_NOTE = "FP32 reference is a reconstructed FP32 trace of extracted weights, not native NVIDIA output."


def rms(x):
    return math.sqrt(float(np.mean(np.square(x,dtype=np.float32),dtype=np.float64)))


def tensor(ref,test, axis=-1, encoding=None):
    if ref.shape!=test.shape or not ref.size:
        raise ValueError("Nonempty aligned tensors required")
    a=np.moveaxis(ref,axis,-1)
    b=np.moveaxis(test,axis,-1)
    d=b.astype(np.float64)-a
    if not np.isfinite(d).all():
        raise ValueError("Nonfinite tensor")
    v=d.reshape(-1,d.shape[-1])
    absolute=np.abs(v)
    out=dict(mismatch=int(np.count_nonzero(d)),per_channel=np.count_nonzero(v,axis=0).tolist(),
             peak=float(absolute.max()),bias=v.mean(axis=0).tolist(),rms=np.sqrt(np.mean(v*v,axis=0)).tolist(),
             p95=np.percentile(absolute,95,axis=0).tolist(),p99=np.percentile(absolute,99,axis=0).tolist(),
             maximum=absolute.max(axis=0).tolist(),dtype=str(a.dtype),shape=list(ref.shape))
    if encoding:
        bits,scale,zero=encoding
        out.update(bits=bits,scale=scale,zp=zero,decoded_rms=[s*scale for s in out["rms"]],
                   endpoints=[int(((x==0)|(x==2**bits-1)).sum()) for x in (a,b)],
                   clipped=None)
    return out


def image(source,control,trial,prev=None,cut=False):
    if not (source.shape==control.shape==trial.shape and source.ndim==3 and source.shape[-1]==3):
        raise ValueError("Expected matching RGB samples")
    a=control.astype(np.float32)-source
    b=trial.astype(np.float32)-source
    delta=b-a
    scale,err=rms(a),rms(delta)
    mag=np.abs(delta)
    luma=source.mean(axis=-1,dtype=np.float32)
    result=dict(mismatch=int(np.count_nonzero(delta)),max=float(mag.max()),mae=float(mag.mean()),
                psnr=20*math.log10(255/err) if err else None,edit_rms=scale,error_rms=err,
                relative=err/scale if scale>=FLOOR else None,
                gain=float(np.mean(b*a,dtype=np.float64)/scale**2) if scale>=FLOOR else None,
                sign_reversals=int(np.count_nonzero((a*b<0)&(np.abs(a)>=1))),
                high_frequency=float(np.abs(np.diff(delta,axis=1)).mean()),
                channel_bias=delta.mean(axis=(0,1),dtype=np.float64).tolist(),
                temporal=None,cut=cut)
    for tag,mask in (("shadow",luma<40),("highlight",luma>215)):
        if mask.any():
            result[tag]=dict(mae=float(mag[mask].mean()),stock=float(a[mask].mean()),trial=float(b[mask].mean()))
    # A step across an 8-pixel line is reported independently of global MAE.
    edge=np.abs(np.diff(delta,axis=1))
    result["grid8"]=float(edge[:,7::8].mean()) if edge.shape[1]>=8 else None
    if prev is not None:
        old_luma,old_delta=prev
        if not cut:
            dt=np.abs(delta-old_delta).mean(axis=-1)
            result["temporal"]=float(dt.mean())
            change=np.abs(luma-old_luma)
            for k,m in (("still",change<1),("moving",change>16)):
                result[k]=float(dt[m].mean()) if m.any() else None
    return result,(luma,delta)


def screen(rows,raw_exact,history_exact,limits=None):
    """A screen is not deployment authorization. Never score away missing motion."""
    if not rows or not any(r["temporal"] is not None for r in rows):
        return "unverified"
    if all(not r["mismatch"] for r in rows) and raw_exact and history_exact:
        return "byte-matched"
    for label,bounds in LIMITS.items():
        def ok(r):
            return ((r["psnr"] is None or r["psnr"]>=bounds["psnr"]) and r["mae"]<=bounds["mae"] and
                    (r["relative"] is None or r["relative"]<=bounds["relative"]) and
                    (r["temporal"] is None or r["temporal"]<=bounds["temporal"]) and
                    (not limits or all(r[k]<=limit for k,limit in limits.items())))
        if all(ok(r) for r in rows):
            return label
    return "rejected"


def paired_reference(source, fp32_ref, stock, candidate, prev=(None, None), cut=False, label=None):
    """Compare both quantized stock and candidate outputs against reconstructed FP32 reference."""
    cand_row, next_cand = image(source, fp32_ref, candidate, prev=prev[0], cut=cut)
    stock_row, next_stock = image(source, fp32_ref, stock, prev=prev[1], cut=cut)
    delta_mae = cand_row["mae"] - stock_row["mae"]
    delta_rms = cand_row["error_rms"] - stock_row["error_rms"]
    cand_psnr = cand_row["psnr"]
    stock_psnr = stock_row["psnr"]
    delta_psnr = None if (cand_psnr is None or stock_psnr is None) else (cand_psnr - stock_psnr)
    if abs(delta_rms) > 1e-9:
        closer = "candidate" if delta_rms < 0 else "stock"
    elif abs(delta_mae) > 1e-9:
        closer = "candidate" if delta_mae < 0 else "stock"
    else:
        closer = "tie"
    row = dict(
        frame=label,
        closer=closer,
        delta_mae=delta_mae,
        delta_rms=delta_rms,
        delta_psnr=delta_psnr,
        temporal=cand_row["temporal"],
        stock_temporal=stock_row["temporal"],
        stock=stock_row,
        candidate=cand_row,
        reference_note=FP32_REFERENCE_NOTE,
    )
    return row, (next_cand, next_stock)


def paired_screen(rows, history_ok=True, limits=None):
    """Score arithmetic changes against the reconstructed FP32 reference, surfacing worst-case regression."""
    bounds = dict(PAIRED_LIMITS if limits is None else limits)
    base = dict(
        policy=POLICY_VERSION,
        reference_note=FP32_REFERENCE_NOTE,
        frames=len(rows) if rows else 0,
        wins=0,
        ties=0,
        losses=0,
        mean_delta_mae=None,
        mean_delta_rms=None,
        worst_case=None,
    )
    if not rows or not any(r.get("temporal") is not None for r in rows):
        return dict(base, screen="unverified")
    if not history_ok:
        return dict(base, screen="history failed")

    wins = sum(1 for r in rows if r["closer"] == "candidate")
    ties = sum(1 for r in rows if r["closer"] == "tie")
    losses = sum(1 for r in rows if r["closer"] == "stock")
    worst = max(rows, key=lambda r: (r["delta_rms"], r["delta_mae"]))
    worst_summary = dict(
        frame=worst.get("frame"),
        closer=worst["closer"],
        delta_rms=worst["delta_rms"],
        delta_mae=worst["delta_mae"],
        delta_psnr=worst["delta_psnr"],
        stock_mae=worst["stock"]["mae"],
        candidate_mae=worst["candidate"]["mae"],
        stock_rms=worst["stock"]["error_rms"],
        candidate_rms=worst["candidate"]["error_rms"],
        temporal=worst.get("temporal"),
    )
    mean_dmae = float(sum(r["delta_mae"] for r in rows) / len(rows))
    mean_drms = float(sum(r["delta_rms"] for r in rows) / len(rows))
    temps = [r["temporal"] for r in rows if r.get("temporal") is not None]
    worst_temp = max(temps) if temps else None

    reg_ok = (
        worst["delta_rms"] <= bounds["max_rms_regression"]
        and worst["delta_mae"] <= bounds["max_mae_regression"]
        and (worst_temp is None or worst_temp <= bounds["max_temporal"])
    )
    if reg_ok and mean_drms <= 1e-9 and wins >= losses:
        verdict = "closer-to-ref" if wins > losses else "parity-ref"
    else:
        verdict = "rejected"
    return dict(
        base,
        screen=verdict,
        wins=wins,
        ties=ties,
        losses=losses,
        mean_delta_mae=mean_dmae,
        mean_delta_rms=mean_drms,
        worst_case=worst_summary,
    )


def haar(z):
    a,b,c,d=np.split(z,4,axis=-2)
    return np.concatenate((a+b+c+d,a-b+c-d,a+b-c-d,a-b-c+d),axis=-2)/4


def mix(a,b,group=8,simd=False):
    if a.shape[0]!=b.shape[0] or a.shape[-1]!=b.shape[-2] or b.shape[-1]!=4 or group not in (1,2,4,8):
        raise ValueError("Independent C4 windows required")
    result=[]
    for i in range(0,len(a),group):
        q,v=a[i:i+group],b[i:i+group]
        if simd:
            out=np.zeros((len(q),q.shape[1],4),np.float64)
            for k in range(q.shape[2]):
                out+=q[:,:,k,None]*v[:,None,k,:]
        else:
            out=q@v
        result.append(out)
    return np.concatenate(result)


def softmax(x):
    e=np.exp(x-x.max(axis=-1,keepdims=True))
    return e/e.sum(axis=-1,keepdims=True)


def proofs(seed=3108):
    """Independent arithmetic controls including incomplete groups, masks and bias."""
    rng=np.random.default_rng(seed)
    rand=rng.standard_normal
    errors={}
    def check(tag,x,y):
        diff=float(np.abs(x-y).max())
        errors[tag]=max(diff,errors.get(tag,0))
        if not np.allclose(x,y,rtol=1e-10,atol=1e-10):
            raise ValueError((tag,diff))
    for case in ("random","constant","peak","impulse","masked"):
        y=rand((11,64,32))
        scores=rand((11,64,64))
        if case=="constant":
            y.fill(.3)
            scores.fill(0)
        if case=="peak":
            scores*=80
        if case=="impulse":
            y.fill(0)
            y[:,9,0]=1
        valid=np.ones((11,64,1))
        if case=="masked":
            scores[:,:,:4]=-np.inf
            valid[:,-13:]=0
        a=softmax(scores)
        x=y*valid
        w,m,j=rand((32,32)),rand((32,4)),rand((32,4))
        bv,bo=rand((32,)),rand((4,))
        v=x@w+valid*bv
        f=w@m
        r=x@j
        target=(a@v)@m+r+bo
        bias=(a@valid)*(bv@m)
        packed=x@np.concatenate((f,j),axis=1)
        check("V1",target,a@(v@m)+r+bo)
        check("V2",target,a@(x@f)+bias+r+bo)
        check("V3",target,a@packed[:,:,:4]+bias+packed[:,:,4:]+bo)
        check("V4",target,(a@x)@f+bias+r+bo)
        check("V5",target,np.concatenate((a@x,x),axis=-1)@np.vstack((f,j))+bias+bo)
        for g in (1,2,4,8):
            for simd in (False,True):
                b=packed[:,:,:4]
                check("V6" if simd else "V7",mix(a,b,g,simd),a@b)
                changed=b.copy()
                changed[-1]+=12
                check("isolated",mix(a,changed,g,simd)[:-1],(a@b)[:-1])
                alt=a.copy()
                alt[1]=0
                check("isolated",mix(alt,b,g,simd)[2:],(a@b)[2:])
        # Gather raster rows 0,1,8,9 and so on, not sequential rows.
        cells=np.arange(64).reshape(4,2,4,2).transpose(0,2,1,3).reshape(16,4)
        pool=lambda z:z[:,cells].mean(2)
        check("D1",pool(target),pool(a@v)@m+pool(r)+bo)
        check("D2",pool(target),(pool(a)@v)@m+pool(r)+bo)
        check("D3",pool(target),((a[:,cells].sum(2)@v)@m)*.25+pool(r)+bo)
        checks=haar(a[:,cells])
        check("Haar",4*haar(checks),a[:,cells])
        s=x[:,cells]
        g=rand((32,))+1
        d=rand((11,16,1,32))
        wt=rand((32,128))
        residual=rand((32,))
        merged=s*g+d
        for tag,t in (("M1",g),("M2",np.where(np.abs(g)<.5,1.,g))):
            scaled=s*(g/t)+d/t
            check(tag,scaled*t,merged)
            check(tag+"-pre",scaled@(wt*t[:,None]),merged@wt)
            check(tag+"-res",scaled*(residual*t),merged*residual)
        coeff=haar(s)*g
        coeff[:,:,:1]+=d
        check("adapter",4*haar(coeff),merged)
    scores=np.array([[10.,0.],[0.,1.]])
    wrong=float(np.max(abs(softmax(scores).mean(0)-softmax(scores.mean(0)))))
    if wrong<.1:
        raise ValueError("logit negative control")
    return dict(maximum=errors,wrong_logits=wrong,dense_cross_window_ratio=8)


def controls():
    source=np.full((32,64,3),100,np.uint8)
    control=source+10
    initial,prev=image(source,control,control)
    tests={}
    for label,trial in (("repeat",control),("attenuation",source+5),("alternating",control+1),
                        ("seams",control.copy())):
        if label=="seams":
            trial[:,::8]+=4
        if label=="alternating":
            _,prev_alt=image(source,control,control-1)
            second,_=image(source,control,trial,prev_alt)
            assert second["temporal"]==2
        else:
            second,_=image(source,control,trial,prev)
        tests[label]=screen([initial,second],label=="repeat",label=="repeat")
    tests["logit"]=screen([dict(initial,logit=.1),dict(initial,temporal=0.,logit=.1)],
                          False,False,{"logit":.01})
    if tests["repeat"]!="byte-matched" or set(v for k,v in tests.items() if k!="repeat")!={"rejected"}:
        raise ValueError(tests)
    return tests


if __name__=="__main__":
    print(controls(), proofs())
