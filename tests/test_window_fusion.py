"""Exercise the research rewrite with independent synthetic rows and unequal head scales."""
import unittest

import numpy as np

from scripts.window_fusion import fuse


def fixture(shift=0, heads=2):
    ops,ts=[],[]
    c=heads*32
    height,width=16,24
    h,w=height-2*shift,width-2*shift
    def tensor(name,shape,scale=1):
        ts.append([name,"0","16","0",str(scale),"32768","4",*map(str,shape),"-"])
        return len(ts)-1
    def op(name,kind,inputs,shape,scale=1,**params):
        name="b05_"+name
        t=tensor(name,shape,scale)
        values=[dict(name=k,**({"values":v} if isinstance(v,list) else {"value":v})) for k,v in params.items()]
        ops.append(dict(name=name,type=kind,inputs=inputs,outputs=[t],params=values))
        return t
    x=tensor("source",(1,h,w,c))
    projs={}
    for side in "qkv":
        projs[side]=op(side+"_c","Conv2d",[x,tensor(side+"w",(1,1,c,c))],(1,h,w,c),
                       stride=[1,1],dilation=[1,1],pad_amount=[0]*4,group=1)
    results=[]
    for j in range(heads):
        base=f"h{j}_"
        qkv=[]
        for side in "qkv":
            scale=1
            a=op(f"{side}s{j}","StridedSlice",[projs[side]],(1,h,w,32),
                 ranges=[0,1,1,0,h,1,0,w,1,32*j,32*(j+1),1])
            if side!="v":
                scale=2+j
                a=op(f"{side}n{j}","L2Norm",[a],(1,h,w,32),scale,axis=3,epsilon=1e-6)
            if shift:
                a=op(f"{side}{j}pad","Pad",[a],(1,height,width,32),scale)
            a=op(base+side+"r1","Reshape",[a],(2,8,3,256),scale)
            a=op(base+side+"t1","Transpose",[a],(2,3,8,256),scale,perm=[0,2,1,3])
            qkv.append(op(base+side+"r2","Reshape",[a],(1,6,64,32),scale))
        score=op(base+"sc","MatMul",qkv[:2],(1,6,64,64))
        t=op(base+"at","MatMul",[score,qkv[2]],(1,6,64,32),j+1)
        t=op(base+"u1","Reshape",[t],(2,3,8,256),j+1)
        t=op(base+"u2","Transpose",[t],(2,8,3,256),j+1,perm=[0,2,1,3])
        t=op(base+"u3","Reshape",[t],(1,height,width,32),j+1)
        if shift:
            t=op(f"uc{j}","StridedSlice",[t],(1,h,w,32),j+1,
                 ranges=[0,1,1,shift,shift+h,1,shift,shift+w,1,0,32,1])
        results.append(t)
    op("hcat","Concat",results,(1,h,w,c),axis=3)
    return ops,ts


def run(ops,ts,shift):
    rng=np.random.default_rng(23)
    vals={0:rng.standard_normal(tuple(map(int,ts[0][7:-1])),dtype=np.float32)}
    for n in ops:
        typ=n["type"]
        t=n["outputs"][0]
        dims=tuple(map(int,ts[t][7:-1]))
        x=vals[n["inputs"][0]]
        if typ=="Reshape":
            y=x.reshape(dims)
        elif typ=="Transpose":
            y=x.transpose(n["params"][0]["values"])
        elif typ=="Conv2d":
            y=np.roll(x,ord(n["name"][4]),axis=-1)*np.float32(.75)+np.float32(.25)
        elif typ=="StridedSlice":
            a=n["params"][0]["values"]
            y=x[tuple(slice(*a[i:i+3]) for i in range(0,12,3))]
        elif typ=="L2Norm":
            y=x/np.sqrt(np.sum(x*x,axis=3,keepdims=True)+np.float32(1e-6))
        elif typ=="Pad":
            y=np.pad(x,((0,0),(shift,shift),(shift,shift),(0,0)))
        elif typ=="MatMul":
            b=vals[n["inputs"][1]]
            y=x@(b.swapaxes(2,3) if n["name"].endswith("_sc") else b)
        elif typ=="Concat":
            y=np.concatenate([vals[i]*float(ts[i][4]) for i in n["inputs"]],axis=3)
        else:
            raise AssertionError(typ)
        assert y.shape==dims
        vals[t]=y
    return vals[t]


class WindowFusion(unittest.TestCase):
    def test_spatial_permutations(self):
        for heads in (2,4):
            for shift in (0,4):
                for mode in ("win_in","win_out","win_both"):
                    with self.subTest(heads=heads,shift=shift,mode=mode):
                        ops,ts=fixture(shift,heads)
                        expected=run(ops,ts,shift)
                        if shift and mode=="win_in":
                            with self.assertRaises(ValueError):
                                fuse(ops,ts,mode)
                            continue
                        info=fuse(ops,ts,mode)
                        self.assertGreater(info["removed_ops"],0)
                        if shift:
                            self.assertFalse(info["shared_inputs"])
                        np.testing.assert_array_equal(expected,run(ops,ts,shift))

    def test_guards(self):
        for issue in ("fanout","scale","permutation","epsilon","kernel","crop"):
            with self.subTest(issue=issue), self.assertRaises(ValueError):
                ops,ts=fixture(4 if issue=="crop" else 0)
                by_name={n["name"][4:]:n for n in ops}
                if issue=="fanout":
                    ops.append(dict(name="extra",inputs=by_name["h0_qt1"]["outputs"],outputs=[]))
                elif issue=="scale":
                    ts[by_name["h0_u1"]["outputs"][0]][4]="0.2"
                elif issue=="permutation":
                    by_name["h1_u2"]["params"][0]["values"]=[0,1,2,3]
                elif issue=="epsilon":
                    by_name["kn0"]["params"][1]["value"]=1e-5
                elif issue=="kernel":
                    ts[by_name["v_c"]["inputs"][1]][7]="3"
                else:
                    by_name["uc1"]["params"][0]["values"][3]=2
                fuse(ops,ts,"win_both")
