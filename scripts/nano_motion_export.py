"""Isolated PyTorch child process for the Nano V81 benchmark."""
from pathlib import Path
import sys


def make(m,batch,home,W):
    import numpy as np
    import torch
    from torch.nn import functional as F

    H=(W*5//8+31)//32*32
    home.mkdir()
    X=F.pad(F.interpolate(batch,(W*5//8,W),mode="bilinear",align_corners=False),(0,0,0,H-W*5//8),mode="replicate")
    stages=[]
    def act(x,sources,op,attrs={}):
        i=len(stages)
        a=x.permute(0,2,3,1).contiguous().numpy()
        stages.append(dict(op=op,inputs=[k for t,k in sources],dims=[1,*a.shape[1:]],maximum=float(abs(a[:8]).max()),attrs=attrs))
        if op=="input" or op=="output":a[8:].tofile(home/(op+".raw"))
        return x,i
    def linear(x,c,bn=None,last=False):
        i=len(stages)
        if isinstance(c,torch.nn.Linear):
            w=c.weight[:,:,None,None];b=c.bias
            y=F.conv2d(x[0],w,b)
            s=1;p=0;dep=False
        else:
            if bn:c=torch.nn.utils.fusion.fuse_conv_bn_eval(c,bn)
            w=c.weight;b=c.bias
            y=c(x[0]);s=c.stride[0];p=c.padding[0];dep=c.groups!=1
        v=w.permute(2,3,1,0).contiguous().numpy()
        v.tofile(home/f'w{i}.raw')
        b.numpy().tofile(home/f'b{i}.raw')
        return act(y,[x],"output" if last else "conv",dict(s=s,p=p,dep=dep,shape=list(v.shape)))
    def relu(x):return act(F.leaky_relu(x[0],.1),[x],"leaky")
    def layer(x,l):return relu(linear(relu(linear(x,l[0],l[1])),l[3],l[4]))
    def pool(x,h,w):return act(F.avg_pool2d(x[0],(h,w)),[x],"pool",dict(h=h,w=w))
    def cat(x,y):return act(torch.cat((x[0],y[0]),1),[x,y],"cat")
    def up(x):return act(F.interpolate(x[0],scale_factor=2,mode="bilinear",align_corners=False),[x],"up")
    inp=act(X,[],"input")
    a=layer(pool(inp,2,2),m.e1)
    b=layer(a,m.e2)
    c=layer(b,m.e3)
    d=layer(c,m.btn)
    e=linear(pool(d,H//16,W//16),m.se.fc[0])
    e=act(e[0].relu(),[e],"relu")
    e=linear(e,m.se.fc[2])
    e=act(e[0].sigmoid(),[e],"sigmoid")
    e=act(d[0]*e[0],[d,e],"mul")
    f=layer(cat(e,c),m.d1)
    g=layer(cat(up(f),b),m.d2)
    h=layer(cat(up(g),a),m.d3)
    out=linear(relu(linear(h,m.head[0])),m.head[2],last=True)
    # Verify that folded batch norms and activation layout still give
    # the original author's motion pixels, before testing quantization.
    _,ref=m(X,True)
    expected=F.interpolate(out[0][:,:2],(H,W),mode="bilinear",align_corners=False)*4
    torch.testing.assert_close(expected,ref,rtol=.001,atol=.001)
    import json
    (home/"stages.json").write_text(json.dumps(stages))


def main():
    import torch
    import numpy as np
    sys.path.insert(0,str(Path(__file__).resolve().parent))
    from bench_nano_sme import load_model
    source,weights,work=map(Path,sys.argv[1:])
    torch.set_num_threads(4)
    torch.set_grad_enabled(False)
    model=load_model(source,weights)
    inp=np.fromfile(work/"pairs.rgb","u1").reshape(12,2,600,960,3)
    batch=torch.from_numpy(inp).permute(0,1,4,2,3).reshape(12,6,600,960).float()/255
    for width in (192,384):
        make(model,batch,work/f"nano{width}",width)


if __name__=="__main__":
    main()
