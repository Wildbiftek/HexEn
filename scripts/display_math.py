"""Offline source-over checks. Numerical agreement is independent of plane assignment."""
from math import isfinite
import random
import struct


def half(x):
    return struct.unpack("<e", struct.pack("<e",x))[0]


def rgba(base, target):
    if len(base)!=3 or len(target)!=3 or not all(isfinite(x) and 0<=x<=1 for x in (*base,*target)):
        raise ValueError("Bounded RGB only")
    delta=[t-i for i,t in zip(base,target)]
    alpha=max(d/(1-i) if d>0 else -d/i if d<0 else 0 for i,d in zip(base,delta))
    return [min(alpha,max(0,d+alpha*i)) for i,d in zip(base,delta)], alpha


def check():
    rng=random.Random(13)
    worst=dict(real=0., fp16=0., bgra8=0., moving=0.)
    for _ in range(8192):
        base=[rng.random() for _ in range(3)]
        target=[rng.random() for _ in range(3)]
        p,a=rgba(base,target)
        for i,t,v in zip(base,target,p):
            if not 0<=v<=a<=1:
                raise ValueError("Invalid premultiplication")
            for key,quantize in (("real",float),("fp16",half),("bgra8",lambda x: round(255*x)/255)):
                worst[key]=max(worst[key],abs(quantize(v)+(1-quantize(a))*i-t))
            j=rng.random()
            worst["moving"]=max(worst["moving"],abs((v+(1-a)*j)-(j+t-i)+a*(j-i)))
    if max(worst["real"],worst["moving"])>1e-12:
        raise ValueError("Blend equation failed")
    sweep=[]
    for eps in [0,1/4096,1/2048,1/1024,1/1023,1/255]:
        for i in (.0625,.5,.875,1.5):
            for d in (.125,-.125):
                for mode,ref in (("raw",0),("base",i),("proxy",.5)):
                    a=half(eps)
                    p=half(d+eps*ref)
                    sweep.append(dict(epsilon=eps,stored_alpha=a,stored_rgb=p,input=i,delta=d,
                                      compensation=mode,error=p+(1-a)*i-(i+d)))
    return dict(max_error=worst,sweep=sweep,domain="pre-display ideal source-over")
