"""Train a small residual motion network locally and compile two V81 HTP grids.

Only generated data is used. The estimator has no relationship to the
enhancement weights. It never needs a game, network connection or PyTorch.
"""
import argparse
from pathlib import Path
import time
import tempfile

import numpy as np

from nrprobe.dependency_check import detect_host_htp_arch
from scripts import dragonfly_v81 as df, fidelity_control as fc
from scripts.tune_npu_strips import ROOT, invoke, require, read, save

HOME = ROOT/"results"/"motion-htp"
GRIDS = {"flow_512":(16,32), "flow_9216":(96,96)}
INPUT = 1/32768
OUTPUT = 1/8192


def examples(seed, count):
    """Patches from two oriented textures plus a third, lower contrast layer.

    The 25 channels are aggregated RGB matching costs at offsets -2..2.
    Generate independent phases for the samples of each block. Corrupt
    matches with exposure shifts, sensor noise, occlusion and unrelated cuts.
    """
    rng=np.random.default_rng(seed)
    x=np.zeros((count,32),np.float32)
    y=np.zeros((count,4),np.float32)
    offsets=np.mgrid[-2:3,-2:3][::-1].reshape(2,25).T.astype(np.float32)
    for start in range(0,count,512):
        n=min(512,count-start)
        def rand(*shape):
            return rng.random((n,*shape),dtype=np.float32)
        half=rand(1)>.5
        residual=(rand(2)-.5)*np.where(rand(1)<.7,1.2,2.4)
        residual[rand() < .13]=0
        # Effective frequency doubles for symmetric midpoint search.
        freq=(rand(3,2)*2-1)*(.09+rand(1,1)*1.25)*(1+half[:,None].astype(float))
        phase=rand(3,16)*6.283185
        amp=(.02+rand(1,1)*.19)*(.3+.7*rand(3,1))
        delta=((offsets[None]-residual[:,None])@freq.transpose(0,2,1)).astype(np.float32)
        diff=(amp[:,None]*(np.sin(phase[:,None]+delta[:,:,:,None])-np.sin(phase[:,None]))).sum(2)
        exposure=(rand(1,1)-.5)*(.01+.16*rand(1,1)**3)
        occ=rand(1,16)<(.03+.65*rand(1,1)**4)
        bad=rand(1,1)<.10
        diff=np.where(occ|bad,(rand(25,16)-.5)*.45,diff+exposure)
        cost=np.abs(diff+(rand(25,16)-.5)*rand(1,1)*.025).mean(-1)
        x[start:start+n]=encode(cost,half)
        quality=np.clip(1-occ.mean(-1)*1.4,0,1)*(~bad[:,:,0])
        y[start:start+n]=np.concatenate((residual,quality,quality*(np.linalg.norm(residual,axis=1,keepdims=True)>.25)),axis=1)
    return x,y


def encode(cost,half):
    x=np.zeros((len(cost),32),np.float32)
    lo,hi=cost.min(1),cost.max(1)
    x[:,:25]=(cost-lo[:,None])/np.maximum(.01,hi-lo)[:,None]
    x[:,25:28]=np.minimum(1,np.stack([lo*8,hi*4,cost[:,12]*8],1))
    x[:,28]=half.ravel()
    return x


def train(seed=211,steps=2400,width=64):
    x,y=examples(seed,49152)
    rng=np.random.default_rng(seed+1)
    weights=[]
    for a,b in ((32,width),(width,width),(width,4)):
        weights.extend([(rng.normal(size=(a,b))*np.sqrt(2/a)).astype(np.float32),
                        np.zeros(b,np.float32)])
    m=[np.zeros_like(p) for p in weights]
    v=[np.zeros_like(p) for p in weights]
    w1,b1,w2,b2,w3,b3=weights
    for step in range(1,steps+1):
        ids=rng.integers(len(x),size=256)
        a=x[ids]
        t=y[ids]
        b=np.maximum(0,a@w1+b1)
        c=np.maximum(0,b@w2+b2)
        err=c@w3+b3-t
        err[:,:2]*=t[:,2:3]
        err[:,2:]*=.4
        e=(err@w3.T)*(c>0)
        f=(e@w2.T)*(b>0)
        grads=[a.T@f,f.sum(0),b.T@e,e.sum(0),c.T@err,err.sum(0)]
        lr=.003*(1-.9*step/steps)*np.sqrt(1-.999**step)/(1-.9**step)
        for p,g,u,s in zip(weights,grads,m,v):
            u*=.9
            u+=.1*g
            s*=.999
            s+=.001*g*g
            p-=lr*u/(np.sqrt(s)+1e-6)
    return weights


def predict(x,weights):
    a,b,c,d,e,f=weights
    return np.maximum(0,np.maximum(0,x@a+b)@c+d)@e+f


def export(folder,weights,name):
    h,w=GRIDS[name]
    folder.mkdir(parents=True)
    tensors,nodes,axes=[],[],{}
    def tensor(label,role,bits,scale,zp,dims,data=None):
        path="-"
        if data is not None:
            path=label+".bin"
            data.tofile(folder/path)
        tensors.append(list(map(str,[label,role,bits,int(data is not None),float(scale),zp,len(dims),*dims,path])))
        return len(tensors)-1
    scale=INPUT
    idx=tensor("features",1,16,scale,0,[1,h,w,32])
    for k in range(3):
        mat,bias=weights[2*k:2*k+2]
        a,b=mat.shape
        key=f"layer{k}"
        scales=np.maximum(np.abs(mat).max(0),1.e-6)/127
        codes=np.rint(mat/scales).astype("i1")
        wi=tensor(key+"w",3,8,scales.max(),0,[1,1,a,b],codes)
        axes[key+"w"]=dict(axis=3,scales=scales.tolist(),offsets=[0]*b)
        bs=scale*scales
        bi=tensor(key+"b",3,32,bs.max(),0,[b],np.rint(bias/bs).astype("<i4"))
        axes[key+"b"]=dict(axis=0,scales=bs.tolist(),offsets=[0]*b)
        final=k==2
        scale=OUTPUT
        out=tensor("motion" if final else key,2 if final else 0,16,scale,32768,[1,h,w,b])
        params=[dict(name="stride",values=[1,1],shape=[2],kind="tensor_u32"),
                dict(name="dilation",values=[1,1],shape=[2],kind="tensor_u32"),
                dict(name="pad_amount",values=[0]*4,shape=[2,2],kind="tensor_u32"),
                dict(name="group",kind="uint",value=1)]
        nodes.append(dict(name=key,type="Conv2d",inputs=[idx,wi,bi],outputs=[out],params=params))
        idx=out
        if not final:
            idx=tensor(key+"r",0,16,scale,0,[1,h,w,b])
            nodes.append(dict(name=key+"r",type="Relu",inputs=[out],outputs=[idx],params=[]))
    lint=df.lint_graph(nodes,tensors)
    require(lint["ok"],str(lint.get("findings")))
    save(folder/"graph.json",nodes)
    save(folder/"axis_scales.json",axes)
    (folder/"tensors.txt").write_text("".join(" ".join(t)+"\n" for t in tensors))
    return dict(name=name,graph="graphs/"+name,graph_options=dict(dlbc=False,opt_level=3))


def verify_sparse(exe,env,home):
    """Packing arbitrary active rows must leave all four output codes unchanged."""
    with tempfile.TemporaryDirectory(dir=HOME) as folder:
        tmp=Path(folder)
        save(tmp/"manifest.json",dict(frames=[dict(**{"in":"input.raw"},out="output.raw")]))
        def infer(name,x):
            x.tofile(tmp/"input.raw")
            invoke(exe,home,["--infer-graph",name,tmp],tmp/"verify.log",env)
            return np.fromfile(tmp/"output.raw","<u2").reshape(len(x),4)
        x=np.rint(examples(717,9216)[0]/INPUT).astype("<u2")
        selected=np.random.default_rng(719).choice(len(x),512,replace=False)
        reference=infer("flow_9216",x)[selected]
        compact=infer("flow_512",x[selected])
        require(np.array_equal(compact,reference),"Sparse motion packing changed output codes")
        return dict(rows=len(selected),identical_codes=int(reference.size))


def compile_bundle(home,weights):
    exe,env,_=fc.tools()
    cfg=dict(format="dlss5_hexagon_unified_v1",preset="motion",share_mode="same_name",
             context_options=dict(weight_sharing=False),
             graph_options=dict(vtcm_mb=8,opt_level=3,rpc_polling_us=1000,dcvs_burst=True,
                                sleep_latency_us=10,hmx_timeout_us=30000,zero_copy_ion=True),
             graphs=[],bench_chains=[])
    graphs=[]
    for name,(h,w) in GRIDS.items():
        cfg["graphs"].append(export(home/"graphs"/name,weights,name))
        graphs.append(dict(name=name,valid=[w,h],field=[w,h],weights_file="",in_tensor="features",
                           out_tensor="motion",in_scale=INPUT,in_zp=0,out_scale=OUTPUT,out_zp=32768))
    save(home/"session.json",cfg)
    invoke(exe,home,["--compile-multi"],home/"compile.log",env)
    invoke(exe,home,["--bench-multi","150"],home/"bench.log",env)
    bench=read(home/"bench.json")
    require(bench["fixed_power_applied"] and bench["zero_copy_ion"],"Missing ION or perf vote")
    save(home/"manifest.json",dict(frames=[dict(**{"in":"input.raw"},out="output.raw")]))
    report=dict(parameters=sum(p.size for p in weights),graphs={})
    for name,(h,w) in GRIDS.items():
        x,y=examples(12345,h*w)
        np.rint(x/INPUT).astype("<u2").tofile(home/"input.raw")
        invoke(exe,home,["--infer-graph",name,home],home/f"{name}.log",env)
        pred=(np.fromfile(home/"output.raw","<u2").reshape(h*w,4).astype(float)-32768)*OUTPUT
        valid=y[:,2]>.7
        delta=np.abs(pred-predict(x,weights))
        epe=np.linalg.norm((pred-y)[:,:2],axis=1)
        base=np.linalg.norm(y[:,:2],axis=1)
        result=dict(qnn=bench["graphs"][name]["qnn_ms"],mean_quant_error=float(delta.mean()),
                    max_quant_error=float(delta.max()),epe=float(epe[valid].mean()),
                    unrefined=float(base[valid].mean()),trusted=int(valid.sum()))
        report["graphs"][name]=result
        print(name,result,flush=True)
        require(delta.mean()<.025 and result["epe"]<.7*result["unrefined"],"Failed hardware parity or accuracy")
    report["sparse"]=verify_sparse(exe,env,home)
    save(home/"motion.json",report)
    save(home/"motion_manifest.json",dict(format="hexen_motion_v1",preset="motion",target_htp_arch="v81",
         graphs=graphs,presets=[]))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--width",type=int,choices=[32,64],default=64)
    args=parser.parse_args()
    require(detect_host_htp_arch()=="v81","This experiment requires a V81 device")
    home=HOME/str(time.time_ns())
    home.mkdir(parents=True)
    print(home.name,flush=True)
    weights=train(width=args.width)
    with fc.device():
        compile_bundle(home,weights)


if __name__=="__main__":
    main()
