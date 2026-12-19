"""Build and check the Nano v17 motion head in isolation on V81. Local weights only."""
import argparse
from pathlib import Path
import subprocess
import time

import numpy as np

from nrprobe.dependency_check import detect_host_htp_arch
from scripts import dragonfly_v81 as df, fidelity_control as fc
from scripts.effect_replay import scene
from scripts.tune_npu_strips import save,read,invoke,require


def graph(home,name):
    src=home/name
    folder=home/"graphs"/name
    folder.mkdir(parents=True)
    stages=read(src/"stages.json")
    tensors,nodes,axes=[],[],{}
    def tensor(label,role,bits,scale,zp,dims,data=None):
        path="-"
        if data is not None:
            path=label+".bin"
            data.tofile(folder/path)
        tensors.append(list(map(str,[label,role,bits,int(data is not None),float(scale),zp,len(dims),*dims,path])))
        return len(tensors)-1
    def dims(k,v):return dict(name=k,kind="tensor_u32",shape=[2,2] if len(v)==4 else [2],values=v)
    def flag(k,val):return dict(name=k,kind="bool",value=val)
    def integer(k,v):return dict(name=k,kind="uint",value=v)
    enc=[];ids=[]
    for i,g in enumerate(stages):
        op=g["op"]; d=g["dims"]; z=g["attrs"]; key="t"+str(i)
        scale=max(.25,g["maximum"]*1.3)/32768
        zp=32768; params=[]
        args=[ids[j] for j in g["inputs"]]
        if args:s0=enc[g["inputs"][0]][0]
        if op=="input":scale,zp=1/65535,0
        elif op=="pool":
            scale,zp=enc[g["inputs"][0]]
            typ="PoolAvg2d"
            size=[z['h'],z['w']]
            params=[dims("filter_size",size),dims("stride",size),dims("pad_amount",[0]*4),flag("count_pad_for_edges",False)]
        elif op in ("conv","output"):
            typ="DepthWiseConv2d" if z["dep"] else "Conv2d"
            w=np.fromfile(src/f"w{i}.raw","<f4").reshape(z["shape"])
            b=np.fromfile(src/f"b{i}.raw","<f4")
            ws=np.maximum(np.abs(w).max((0,1,2)),1.e-6)/127
            ws=np.maximum(ws,np.abs(b)/2.e9/s0)
            wi=tensor(key+'w',3,8,ws.max(),0,list(w.shape),np.rint(w/ws).astype("i1"))
            axes[key+'w']=dict(axis=3,scales=ws.tolist(),offsets=[0]*len(ws))
            bs=ws*s0
            bi=tensor(key+'b',3,32,bs.max(),0,list(b.shape),np.rint(b/bs).astype("<i4"))
            axes[key+'b']=dict(axis=0,scales=bs.tolist(),offsets=[0]*len(bs))
            args.extend([wi,bi])
            params=[dims("stride",[z["s"]]*2),dims("dilation",[1,1]),dims("pad_amount",[z["p"]]*4)]
            if not z["dep"]:params.append(integer("group",1))
        elif op=="leaky":
            # Static signed storage: 32768 would wrap and reverse the slope.
            typ="Prelu"
            args.append(tensor(key+"alpha",3,16,.1/16384,0,[d[-1]],np.full(d[-1],16384,dtype="<u2")))
        elif op=="cat":
            typ="Concat";params=[integer("axis",3)]
        elif op=="up":
            typ="ResizeBilinear";scale,zp=enc[g["inputs"][0]]
            params=[flag("align_corners",False),flag("half_pixel_centers",True)]
        elif op=="sigmoid":
            typ="Sigmoid";scale,zp=1/65535,0
        elif op=="relu":typ="Relu"
        elif op=="mul":typ="ElementWiseMultiply"
        else:raise ValueError(op)
        idx=tensor(key,1 if op=="input" else 2 if op=="output" else 0,16,scale,zp,d)
        ids.append(idx);enc.append((scale,zp))
        if args:nodes.append(dict(name=key,type=typ,inputs=args,outputs=[idx],params=params))
    lint=df.lint_graph(nodes,tensors)
    require(lint['ok'],str(lint.get('findings')))
    save(folder/"graph.json",nodes);save(folder/"axis_scales.json",axes)
    (folder/"tensors.txt").write_text("".join(" ".join(t)+"\n" for t in tensors))
    return enc[-1]


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("source",type=Path,help="Reviewed local NanoModel Python source (executed)")
    p.add_argument("weights",type=Path)
    p.add_argument("--torch-python",required=True,type=Path)
    a=p.parse_args()
    require(detect_host_htp_arch()=="v81","Requires Hexagon V81")
    home=fc.ROOT/"results"/"nano-htp"/str(time.time_ns())
    home.mkdir(parents=True)
    print(home.name,flush=True)
    # First eight centers for calibration and four for held-out comparison.
    centers=(3,7,11,15,19,21,27,31,5,13,17,29)
    with (home/"pairs.rgb").open("wb") as f:
        for i in centers:
            for t in (i-1,i+1):
                scene(t,11)[:,:,2::-1].tofile(f)
    subprocess.run([a.torch_python.resolve(),"-B",Path(__file__).with_name("nano_motion_export.py"),
                    a.source.resolve(),a.weights.resolve(),home],check=True,timeout=180)
    report={}
    exe,env,_=fc.tools()
    names=['nano192','nano384']
    enc={n:graph(home,n) for n in names}
    cfg=dict(format="dlss5_hexagon_unified_v1",preset="motion",share_mode="same_name",context_options=dict(weight_sharing=False),
        graph_options=dict(vtcm_mb=8,opt_level=3,rpc_polling_us=1000,dcvs_burst=True,sleep_latency_us=10,hmx_timeout_us=30000,zero_copy_ion=True),
        graphs=[dict(name=n,graph="graphs/"+n,graph_options=dict(dlbc=False,opt_level=3)) for n in names],bench_chains=[])
    save(home/"session.json",cfg)
    with fc.device():
        invoke(exe,home,["--compile-multi"],home/"compile.log",env)
        invoke(exe,home,["--bench-multi","150"],home/"bench.log",env)
        bench=read(home/"bench.json")
        require(bench["fixed_power_applied"] and bench["zero_copy_ion"],"No ION or performance vote")
        for name in names:
            src=home/name
            frames=[]
            for i,x in enumerate(np.fromfile(src/"input.raw","<f4").reshape(4,-1)):
                np.rint(x*65535).astype("<u2").tofile(home/f"in{i}.raw")
                frames.append({"in":f"in{i}.raw","out":f"out{i}.raw"})
            save(home/"manifest.json",dict(frames=frames))
            invoke(exe,home,["--infer-graph",name,home],home/f"check-{name}.log",env)
            scale,zp=enc[name]
            pred=np.stack([(np.fromfile(home/f"out{i}.raw","<u2").astype(float)-zp)*scale for i in range(4)])
            ref=np.fromfile(src/"output.raw","<f4").reshape(4,-1)
            diff=abs(pred-ref).reshape(-1,3)
            report[name]=dict(timing=bench["graphs"][name]["qnn_ms"],
                              mean_error=diff.mean(0).tolist(),peak_error=diff.max(0).tolist())
            print(name,report[name],flush=True)
            require(np.isfinite(diff).all() and diff[:,:2].mean()<.001 and diff[:,2].mean()<.02,
                    "Motion or blend deviated from the local float reference")
    save(home/"validation.json",report)


if __name__=="__main__":
    main()
