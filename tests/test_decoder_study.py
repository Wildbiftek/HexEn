"""Synthetic coverage for the final shifted C32 decoder schedules."""
from copy import deepcopy
import unittest

import numpy as np

from scripts import decoder_bands as decoder

try:
    from .test_tune_npu_strips import fixture
except ImportError:
    from test_tune_npu_strips import fixture


def network():
    strips, ts = fixture()
    for n in strips:
        n["name"] = n["name"].replace("b00_", "b70_")
        ts[n["outputs"][0]][0] = n["name"]
    ts[-1][1] = "0"
    nodes = []

    def tensor(name, shape, role="0"):
        ts.append([name,role,"16","0","0.25","13","4",*map(str,shape),"-"])
        return len(ts)-1

    def add(key, kind, inputs, dst, params):
        nodes.append(dict(name="b70_"+key, type=kind, inputs=inputs, outputs=[dst], params=params))
        return dst

    real = (1,32,16,32)
    x = add("fadd","ElementWiseAdd",[],tensor("b70_fadd",real),[])
    conv = [dict(name="stride",values=[1,1]),dict(name="dilation",values=[1,1]),
            dict(name="pad_amount",values=[0,0,0,0]),dict(name="group",value=1)]
    def project(letter, data, channels):
        w = tensor(letter+"_w",(1,1,32,channels),"3")
        b = tensor(letter+"_b",(1,1,1,channels),"3")
        return add(letter+"_c","Conv2d",[data,w,b],tensor(letter+"_c",(*real[:3],channels)),deepcopy(conv))
    raw = [project(k,x,32) for k in "qkv"]
    for i,k in enumerate("qk"):
        raw[i] = add(k+"n0","L2Norm",[raw[i]],tensor(k+"n0",real),
                     [dict(name="axis",kind="uint",value=3),dict(name="epsilon",kind="float",value=1e-6)])
    for i,k in enumerate("qkv"):
        ts[i][1] = "0"
        add(k+"0pad","Pad",[raw[i]],i,
            [dict(name="scheme",kind="uint",value=0),
             dict(name="pad_amount",kind="tensor_u32",shape=[4,2],values=[0,0,4,4,4,4,0,0]),
             dict(name="pad_constant_value",kind="float",value=0.0)])
    nodes.extend(strips)
    crop = add("uc0","StridedSlice",strips[-1]["outputs"],tensor("b70_uc0",real),
               [dict(name="ranges",values=[0,1,1,4,36,1,4,20,1,0,32,1])])
    project("prhd",crop,4)
    return nodes,ts


def evaluate(nodes, ts):
    rng = np.random.default_rng(76)
    x = rng.integers(-64,64,(1,32,16,32)).astype(np.float32)
    x[:,19:21,:,:] = 0
    values = {}
    taps = {}
    for op in nodes:
        kind = op["type"]
        inputs = [values[i] for i in op["inputs"] if i in values]
        dst, = op["outputs"]
        if op["name"] == "b70_fadd":
            y = x
        elif kind == "Conv2d":
            key = ts[op["inputs"][1]][0]
            y = inputs[0][..., :int(ts[dst][10])] * {"q_w":1,"k_w":-1,"v_w":3,"prhd_w":2}[key]
        elif kind == "L2Norm":
            a, = inputs
            y = a / np.maximum(np.sqrt((a*a).sum(axis=3,keepdims=True)),1e-6)
        elif kind == "Pad":
            y = np.pad(inputs[0],np.array(op["params"][1]["values"]).reshape(4,2))
        elif kind == "StridedSlice":
            r = op["params"][0]["values"]
            y = inputs[0][tuple(slice(*r[i:i+3]) for i in range(0,12,3))]
        elif kind == "Concat":
            y = np.concatenate(inputs,axis=1)
        elif kind == "Reshape":
            y = inputs[0].reshape(tuple(map(int,ts[dst][7:11])))
        elif kind == "Transpose":
            y = inputs[0].transpose(op["params"][0]["values"])
        elif kind == "MatMul":
            a,b = inputs
            y = a @ (b.swapaxes(2,3) if op["name"].endswith("_sc") else b)
        elif kind == "ElementWiseAdd":
            y = inputs[0]
        elif kind == "Softmax":
            y = np.exp(inputs[0])
            y /= y.sum(axis=3,keepdims=True)
        else:
            raise AssertionError(kind)
        if op["name"].endswith(("qr2","kr2","vr2")):
            taps[op["name"]] = y
        assert list(y.shape) == list(map(int,ts[dst][7:11]))
        values[dst] = y
    return taps, y


class DecoderStudy(unittest.TestCase):
    def test_shifted_padding_normalization_and_reassembly(self):
        original = network()
        taps, expected = evaluate(*original)
        self.assertEqual(len(taps),6)
        for mode in ("qkv","head","qkv+head"):
            with self.subTest(mode=mode):
                nodes,ts = deepcopy(original)
                decoder.transform(nodes,ts,{},mode)
                trial, output = evaluate(nodes,ts)
                for name in taps:
                    np.testing.assert_array_equal(trial[name],taps[name])
                np.testing.assert_array_equal(output,expected)

    def test_reject_changed_contract(self):
        for name in ("padding","projection","crop","axis","scale","fanout","peraxis","stage"):
            nodes,ts = network()
            lookup = {n["name"]:n for n in nodes}
            axes = {}
            if name == "padding": lookup["b70_q0pad"]["params"][1]["values"][2] = 0
            if name == "projection": lookup["b70_prhd_c"]["params"][0]["values"][1] = 2
            if name == "crop": lookup["b70_uc0"]["params"][0]["values"][3] = 0
            if name == "axis": lookup["b70_qn0"]["params"][0]["value"] = 2
            if name == "scale": ts[1][4] = "0.5"
            if name == "fanout": nodes.append(dict(name="external",inputs=[0]))
            if name == "peraxis": axes["b70_fadd"] = {}
            if name == "stage": nodes.pop(2)
            with self.subTest(name=name), self.assertRaises((ValueError,KeyError)):
                decoder.transform(nodes,ts,axes,"qkv+head")

    def test_advance_preserves_consumers(self):
        def node(name,kind,inputs,dst):
            return dict(name=name,type=kind,inputs=inputs,outputs=[dst])
        nodes = [node("b00_end","ElementWiseAdd",[],0),node("pool0_pool","PoolAvg2d",[0],1),
                 node("b69_end","ElementWiseAdd",[1],2),node("m70_smul","ElementWiseMultiply",[0,3],4),
                 node("m70_madd","ElementWiseAdd",[2,4],5)]
        original = deepcopy(nodes)
        decoder.advance_shortcut(nodes,[None,None,None,["static","3"]])
        self.assertEqual(nodes,[original[i] for i in (0,1,3,2,4)])
        nodes.append(node("unknown","Convert",[0],6))
        with self.assertRaises(ValueError):
            decoder.advance_shortcut(nodes,[])

    def test_band_scale_order(self):
        nodes = [dict(name="b00_end",type="ElementWiseAdd",outputs=[0],inputs=[]),
                 dict(name="pool0_pool",type="PoolAvg2d",outputs=[1],inputs=[0]),
                 dict(name="b69_end",type="ElementWiseAdd",outputs=[2],inputs=[1])]
        for i in range(18):
            nodes.extend([dict(name=f"tile{i}_slice",type="StridedSlice",inputs=[0],outputs=[4+2*i]),
                          dict(name=f"tile{i}_m70_smul",type="ElementWiseMultiply",
                               inputs=[4+2*i,3],outputs=[5+2*i])])
        original = deepcopy(nodes)
        decoder.advance_shortcut(nodes,[None,None,None,["static","3"]])
        self.assertEqual(nodes,original[:2]+original[3:]+[original[2]])

    def test_head_order_preserves_separate_quantizers(self):
        from scripts.decoder_heads import group_heads
        nodes = [dict(name=f"b05_{s}_c",type="Conv2d",outputs=[i],inputs=[]) for i,s in enumerate("qk")]
        ts = [None,None]
        for h in range(2):
            for i,s in enumerate("qk"):
                x = len(ts)
                ts.extend([[f"b05_{s}{h}","0","16","0",str(.001*(1+j+h+i)),"13","4","1","8","8","32","-"]
                           for j in (0,1)])
                nodes.append(dict(name=f"b05_{s}s{h}",type="StridedSlice",inputs=[i],outputs=[x]))
                nodes.append(dict(name=f"b05_{s}n{h}",type="L2Norm",inputs=[x],outputs=[x+1],
                                  params=[dict(name="axis",kind="uint",value=3),
                                          dict(name="epsilon",kind="float",value=1e-6)]))
            nodes.append(dict(name=f"attention{h}",type="MatMul",inputs=[x-1,x+1],outputs=[20+h]))
        a,b = deepcopy((nodes,ts))
        group_heads(nodes,ts,[("b05",2)])
        self.assertEqual(ts,b)
        self.assertCountEqual(nodes,a)
        self.assertEqual([n["name"] for n in nodes[2:6]],["b05_qs0","b05_qn0","b05_qs1","b05_qn1"])
        a[3]["params"][0]["value"] = 2
        with self.assertRaises(ValueError):
            group_heads(a,b,[("b05",2)])

    def test_compile_and_reuse_identical_graph(self):
        from pathlib import Path
        import tempfile
        from unittest.mock import patch
        from scripts import decoder_study as study

        def emit(src,dst,mode):
            dst.mkdir(parents=True)
            (dst/"test").write_text(mode)
            return {"nodes":5}

        def compile_graph(home,cfg,exe,env,timeout):
            (home/"context").mkdir()
            binary = home/"context/context.bin"
            binary.write_bytes(b"synthetic")
            study.q.save(home/"compile.json",{})
            return dict(binary_sha=study.q.digest(binary),compiled_sha=study.q.digest(home/"compile.json"))

        with tempfile.TemporaryDirectory() as tmp, patch.object(study,"HOME",Path(tmp)), \
                patch.object(study,"emit",side_effect=emit), patch.object(study.g.c,"identity",return_value={}), \
                patch.object(study.g.c,"graph_key",side_effect=lambda p:(p/"test").read_text()), \
                patch.object(study.g.c,"compile_context",side_effect=compile_graph) as compile_fn:
            src = Path(tmp)/"g_448"
            src.mkdir()
            (src/"test").write_text("source")
            args = (256,src,dict(graphs=[dict(graph="graphs/g_448")]),"head",(None,None,None))
            result = study.build(*args)
            self.assertEqual(study.build(*args),result)
            self.assertEqual(compile_fn.call_count,1)
            (result/"graphs/g_448/test").write_text("changed")
            with self.assertRaises(ValueError):
                study.build(*args)

    def test_norm_probe_keeps_vectors_intact(self):
        from scripts.decoder_micro import shapes, probes
        source = ["x","0","16","0","0.001","30000","4","1","36","64","32","-"]
        samples = probes(source)
        np.testing.assert_array_equal(samples[1][::4],30000)
        for h,w in shapes(source,source):
            for x in samples:
                np.testing.assert_array_equal(x.reshape(1,h,w,32).reshape(-1,32),x)
        invalid = source.copy()
        invalid[7] = "2"
        with self.assertRaises(ValueError):
            shapes(invalid,invalid)

    def test_interior_views_round_trip_all_heads(self):
        from scripts.decoder_heads import fold_heads
        n,t = [],[]
        for i in (*range(5,15), *range(56,66)):
            heads = 2 if i <= 8 or i >= 62 else 4
            w = 112 if heads==2 else 56
            for letter in "qk":
                for h in range(heads):
                    x = len(t)
                    name = f"b{i:02}_{letter}n{h}"
                    t.extend([[name+str(j),"0","16","0",str(.001*(j+1)),"13","4",
                               "1","8",str(w),"32","-"] for j in range(2)])
                    n.append(dict(name=f"b{i:02}_{letter}s{h}",type="StridedSlice",outputs=[x]))
                    n.append(dict(name=name,type="L2Norm",inputs=[x],outputs=[x+1],
                                  params=[dict(name="axis",kind="uint",value=3),
                                          dict(name="epsilon",kind="float",value=1e-6)]))
        for mode,count in (("mid",32),("deep",96),("middeep",128),("wide",32)):
            ops,ts = deepcopy((n,t))
            fold_heads(ops,ts,{},mode)
            self.assertEqual(len(ops),len(n)+count*2)
            self.assertEqual(ts[:len(t)],t)
            for index,op in enumerate(ops):
                if op["type"] != "Reshape" or not op["name"].endswith("_in"):
                    continue
                norm,restore = ops[index+1:index+3]
                self.assertEqual(norm["inputs"],op["outputs"])
                self.assertEqual(norm["outputs"],restore["inputs"])
                raw = ts[op["inputs"][0]]
                inner = ts[norm["inputs"][0]]
                self.assertEqual(inner[1:8],raw[1:8])
                output = ts[restore["outputs"][0]]
                self.assertEqual(ts[norm["outputs"][0]][1:8],output[1:8])
                self.assertEqual(inner[10],"32")
                self.assertEqual(int(inner[8])*int(inner[9]),int(raw[8])*int(raw[9]))
        with self.assertRaises(ValueError):
            fold_heads(n,t,{t[0][0]:{}},"mid")
