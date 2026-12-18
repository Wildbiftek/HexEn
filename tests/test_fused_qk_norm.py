"""Weight-free checks for paired Q/K normalization experiments."""
import copy
import unittest

import numpy as np

from scripts import fused_qk_norm as fq, v81_norm_probe as probe


def fixture():
    ops, ts = [], []
    for side, scale in (("q", "0.002"), ("k", "0.003")):
        stem = "b24_"+side
        i = len(ts)
        for suffix, role, step in (("in","1",scale), ("4r","0",scale),
                                   ("n4","0","0.00003"), ("nr","2","0.00003")):
            ts.append([stem+suffix,role,"16","0",step,"32768","4","1","8","16","32","-"])
        for j, suffix in enumerate(("4r","n4","nr")):
            op = probe.graph(8,16)[0][0] if j == 1 else dict(type="Reshape",params=[])
            ops.append(dict(op,name=stem+suffix,inputs=[i+j],outputs=[i+j+1]))
    return ops, ts


class FusedNormTests(unittest.TestCase):
    def test_pack_rejects_clipping(self):
        q = np.full((3,32),32768,dtype=np.uint16)
        k = q.copy()
        joined = fq.pack(q,k,32912,32767)
        self.assertTrue(np.all(joined[:3]==32624))
        self.assertTrue(np.all(joined[3:]==32769))
        q[0,0] = 0
        self.assertIsNone(fq.pack(q,k,32912,32767))
        q[0,0] = 32768
        k[-1,-1] = 65535
        self.assertIsNone(fq.pack(q,k,32912,32767))

    def test_fusion_keeps_codes_and_split_boundary(self):
        ops,ts = fixture()
        original = copy.deepcopy(ts)
        self.assertEqual(fq.fuse(ops,ts,"unit.bin")["merged_pairs"],["b24"])
        self.assertEqual(ts[:len(original)],original)
        self.assertEqual(sum(op["type"]=="L2Norm" for op in ops),1)
        self.assertEqual(next(op for op in ops if op["type"]=="Split")["outputs"],[2,6])
        self.assertEqual(ts[-1][7:11],["1","16","16","32"])
        self.assertAlmostEqual(float(ts[8][4])*32768*float(ts[5][4])/float(ts[1][4]),1.)
        available={i for i,t in enumerate(ts) if t[1] in ("1","3")}
        for op in ops:
            self.assertTrue(available.issuperset(op["inputs"]))
            self.assertTrue(available.isdisjoint(op["outputs"]))
            available.update(op["outputs"])
        self.assertEqual(len(available),len(ts))

    def test_refuse_unsafe_pairs(self):
        for index,field,value in ((5,5,"32769"),(6,4,"0.0001"),(1,10,"64")):
            ops,ts=fixture()
            ts[index][field]=value
            original=copy.deepcopy((ops,ts))
            with self.assertRaises(ValueError):
                fq.fuse(ops,ts,"unit.bin")
            self.assertEqual(original,(ops,ts))

    def test_two_step_reference_stays_in_range(self):
        raw=probe.vectors(256)
        raw[5:7]=[np.zeros(32),np.full(32,65535)]
        codes=probe.two_step_reference(raw)
        self.assertEqual(codes.dtype,np.uint16)
        self.assertTrue(np.all(codes[0]==32768))
        self.assertLessEqual(int(np.abs(codes.astype(int)-probe.reference(raw)).max()),2)
