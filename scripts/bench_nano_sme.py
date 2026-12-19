"""Offline ARM64 SME comparison. Supply trusted NanoModel Python source, weights and test DLL."""
import argparse
import copy
import ctypes
import importlib.util
from pathlib import Path
import statistics
import time


def load_model(source,weights):
    import torch
    spec=importlib.util.spec_from_file_location("local_nano",source)
    module=importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    baseline=module.NanoModel().eval()
    baseline.load_state_dict(torch.load(weights,map_location="cpu",weights_only=True),strict=True)
    return baseline


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("source",type=Path,help="Local reviewed Python file defining NanoModel (executed)")
    p.add_argument("weights",type=Path)
    p.add_argument("dll",type=Path,help="Built motion_sme.dll")
    p.add_argument("--rounds",type=int,default=12)
    args=p.parse_args()
    import torch
    torch.set_num_threads(4)
    torch.set_num_interop_threads(1)
    torch.manual_seed(512)
    torch.set_grad_enabled(False)
    baseline=load_model(args.source,args.weights)
    accelerated=copy.deepcopy(baseline)
    dll=ctypes.CDLL(str(args.dll.resolve()))
    fn=dll.pointwise
    fn.argtypes=[ctypes.c_void_p]*3+[ctypes.c_size_t]*3
    fn.restype=ctypes.c_int
    calls=0

    def install(layer):
        if layer.groups!=1 or layer.stride!=(1,1) or layer.padding!=(0,0):
            raise ValueError("Expected a dense pointwise convolution")
        kernel=layer.weight[:,:,0,0].T.contiguous()

        def project(x):
            nonlocal calls
            x=x.contiguous()
            batch,k,h,w=x.shape
            if batch!=1 or k!=kernel.shape[0] or x.dtype!=torch.float32 or not x.is_cpu:
                raise ValueError("Expected CPU batch-one NCHW float input")
            out=torch.empty(1,kernel.shape[1],h,w)
            if fn(x.data_ptr(),kernel.data_ptr(),out.data_ptr(),h*w,k,kernel.shape[1])!=1:
                raise RuntimeError("SME unavailable, unsupported vector length or misaligned shape")
            calls+=1
            if layer.bias is not None:
                out.add_(layer.bias.view(1,-1,1,1))
            return out
        layer.forward=project

    for layer in accelerated.modules():
        if isinstance(layer,torch.nn.Conv2d) and layer.kernel_size==(1,1):
            install(layer)
    for w,h in ((192,128),(384,256)):
        results=[[],[]]
        x=torch.rand(1,6,h,w)
        before=calls
        with torch.inference_mode():
            for _ in range(3):
                a,flow=baseline(x,True)
                b,test=accelerated(x,True)
                torch.testing.assert_close(flow,test,rtol=.0001,atol=.0001)
                torch.testing.assert_close(a,b,rtol=.0001,atol=.0001)
            for i in range(args.rounds):
                for index in ((0,1) if i%2==0 else (1,0)):
                    model=(baseline,accelerated)[index]
                    start=time.perf_counter()
                    model(x,True)
                    results[index].append((time.perf_counter()-start)*1000)
        if calls-before!=7*(3+args.rounds):
            raise RuntimeError("Unexpected number of SME calls")
        print(w,h,"SME calls",calls-before,"max flow difference",float((flow-test).abs().max()),
              "median ms (PyTorch, SME)",[round(statistics.median(t),3) for t in results],flush=True)


if __name__=="__main__":
    main()
