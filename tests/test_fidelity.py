"""Weight-free, device-independent regression cases for the private study."""
import tempfile
import unittest
from pathlib import Path

import numpy as np

from scripts import fidelity, fidelity_c32 as graph, fidelity_numbers as numbers
from scripts import fidelity_reference as ref, fidelity_player as player, fidelity_validate as validation
from scripts.fidelity_search import Trial


def fixture(root):
    """A single real-format attention branch. No downloaded tensors."""
    (root/"weights").mkdir()
    tensors=[]
    ops=[]
    field=(1,8,8,32)
    def tensor(name,shape=field,role=0,data=None):
        file="-"
        if data is not None:
            role=3
            file="weights/"+name+".bin"
            data.tofile(root/file)
        tensors.append(list(map(str,[name,role,16,1 if data is not None else 0,1,0,len(shape),*shape,file])))
        return len(tensors)-1
    def op(name,kind,inputs,params=None,shape=field):
        y=tensor(name,shape)
        ops.append(dict(name=name,type=kind,inputs=inputs,outputs=[y],params=params or []))
        return y
    def proj(name,x):
        w=np.eye(32,dtype="<i2").reshape(1,1,32,32)
        b=np.zeros(32,dtype="<i2")
        iw=tensor(name+"_w",w.shape,data=w)
        ib=tensor(name+"_b",b.shape,data=b)
        return op(name,"Conv2d",[x,iw,ib],[dict(name="group",value=1),
            dict(name="pad_amount",values=[0,0,0,0]),dict(name="stride",values=[1,1])])
    x=tensor("input",role=1)
    axis=[dict(name="axis",value=3)]
    q=op("b00_qn0","L2Norm",[proj("b00_q_c",x)],axis)
    k=op("b00_kn0","L2Norm",[proj("b00_k_c",x)],axis)
    v=proj("b00_v_c",x)
    logits=op("b00_logits","MatMul",[q,k],shape=(1,1,64,64))
    a=op("b00_pr","Softmax",[logits],axis,(1,1,64,64))
    value=op("b00_pack","Reshape",[v],shape=(1,1,64,32))
    z=op("b00_h0_at","MatMul",[a,value],shape=(1,1,64,32))
    y=proj("b00_proj_c",op("b00_unpack","Reshape",[z]))
    end=op("b00_end","ElementWiseAdd",[y,x])
    tensors[end][1]="2"
    graph.q.save(root/"graph.json",ops)
    graph.q.save(root/"axis_scales.json",{})
    (root/"tensors.txt").write_text("".join(" ".join(row)+"\n" for row in tensors))
    return graph.Graph(root)


class Fidelity(unittest.TestCase):
    def test_mathematical_controls(self):
        proof=numbers.proofs()
        self.assertLess(max(proof["maximum"].values()),1e-10)
        self.assertGreater(proof["wrong_logits"],.1)
        self.assertEqual(numbers.controls()["alternating"],"rejected")

    def test_window_phase(self):
        x=np.arange(16*24*2).reshape(16,24,2)
        for pad in ((0,0,0,0),(4,4,4,4),(0,0,4,4),(4,4,0,0)):
            packed=ref.windows(x,pad)
            np.testing.assert_array_equal(ref.raster(packed,pad,16,24),x)
            if pad[0]:
                self.assertFalse(packed[0,:32].any())
        with self.assertRaises(ValueError):
            numbers.mix(np.ones((2,64,64)),np.ones((1,64,4)))

    def test_valid_fold_and_idempotence(self):
        with tempfile.TemporaryDirectory() as t:
            g=fixture(Path(t))
            self.assertTrue(g.inventory()["b00"]["eligible"])
            v_sha=graph.q.digest(Path(t)/"weights/b00_v_c_w.bin")
            g.rewrite("b00")
            g.write()
            self.assertNotIn("b00_v_c_w",g.id)
            self.assertEqual(v_sha,graph.q.digest(Path(t)/"weights/b00_v_c_w.bin"))
            self.assertIn("b00_fold",g.op)
            self.assertFalse(g.inventory()["b00"]["eligible"])
            with self.assertRaises((ValueError,KeyError)):
                g.rewrite("b00")

    def test_side_consumer_and_bad_heads(self):
        for case in ("side","head","bias","axis","tie"):
            with self.subTest(case=case),tempfile.TemporaryDirectory() as t:
                g=fixture(Path(t))
                if case=="side":
                    g.op["b00_end"]["inputs"][1]=g.id["b00_v_c"]
                elif case=="head":
                    g.op["b00_h0_at"]["name"]="b00_h1_at"
                elif case=="bias":
                    np.ones(32,"<i2").tofile(g.src/"weights/b00_v_c_b.bin")
                elif case=="axis":
                    g.op["b00_pr"]["params"][0]["value"]=1
                else:
                    g.op["b00_q_c"]["inputs"][1]=g.op["b00_v_c"]["inputs"][1]
                g.index()
                if case=="tie":
                    g.rewrite("b00")
                    g.write()
                    self.assertIn("b00_v_c_w",g.id)
                else:
                    self.assertFalse(g.inventory()["b00"]["eligible"])

    def test_quality(self):
        s=np.full((16,16,3),140,np.uint8)
        a,prev=numbers.image(s,s,s)
        b,_=numbers.image(s,s,s+1,prev)
        self.assertIsNone(b["relative"])
        self.assertEqual(b["temporal"],1)
        self.assertEqual(numbers.screen([a],True,True),"unverified")
        self.assertNotEqual(numbers.screen([a,dict(a,temporal=0.)],False,False),"byte-matched")
        self.assertEqual(validation.tier([dict(games=False)]),"unverified")
        self.assertEqual(validation.tier([dict(games=True,exact=False,history_ok=False,screen="near")]),"history failed")

    def test_no_cross_tier_combinations(self):
        group=Trial("a",384,("b00","b01"),"V3")
        rows=fidelity.members(group)
        self.assertEqual(len(rows),3)
        ev={s:dict(quality=dict(tier="near",dataset="model",split="validation",policy=numbers.POLICY_VERSION)) for s in rows}
        self.assertTrue(fidelity.admissible(group,ev,"model"))
        self.assertFalse(fidelity.admissible(group,ev,"other"))
        ev[rows[0]]["quality"]["tier"]="byte-matched"
        self.assertFalse(fidelity.admissible(group,ev,"model"))
        ev.pop(rows[0])
        self.assertFalse(fidelity.admissible(group,ev,"model"))

    def test_strategy_checks(self):
        for t in (Trial("a",640,batch=2),Trial("b",384,mask=("b01","b01")),
                  Trial("a",384,terminal="V7"),Trial("a",640,schedule="e6d4"),
                  Trial("b",384,terminal="V4",width=8)):
            with self.assertRaises(ValueError):
                t.validate()
        self.assertEqual(len(fidelity.group_masks(["b00","b01","b02","b28","b29"],"b30")),4)
        for preset in fidelity.PRESETS:
            self.assertTrue(fidelity.options([preset,"--dry-run"]).dry_run)

    def test_split_fails_closed(self):
        with self.assertRaises(ValueError):
            player.validate_split(dict(calibration={},validation={},final={}))

    def test_prompted_mixed_precision_is_separate(self):
        s=Trial("b",384,terminal="V2",mix_bits=16)
        s.validate()
        self.assertEqual(fidelity.members(s),[s])
        with self.assertRaises(ValueError):
            Trial("a",384,terminal="V2",mix_bits=16).validate()
        with self.assertRaises(ValueError):
            Trial("b",384,terminal="V1",mix_bits=16).validate()

    def test_real_zero_and_window_isolation(self):
        from scripts.fidelity_windows import fixtures
        for bits in (8,16):
            samples=list(fixtures(bits,8,16))
            tag,p,v=samples[0]
            self.assertTrue(np.all(v[:,:,4:]==2**(bits-1)))
            self.assertTrue(np.all(p.sum(axis=-1)==2**bits-1))
            for tag,a,b in samples[1:-1]:
                i=int(tag[1:])
                others=np.arange(8)!=i
                self.assertTrue(np.array_equal(a[others],p[others]))
                self.assertTrue(np.array_equal(b[others],v[others]))
            self.assertTrue(np.all(samples[-1][2][-1]==2**(bits-1)))

    def test_reference_accuracy_cannot_override_raw_mismatch(self):
        from scripts.fidelity_ladder import rank
        def arm(ms):
            return dict(htp=dict(spill_fill_buffer_bytes=128),samples=[
                dict(pattern_sha256="same",median_ms=ms,p95_ms=ms,npu_mj=None,soc_mj=None)
                for _ in range(4)])
        timing=dict(arms=dict(control=arm(3),trial=arm(2)))
        self.assertEqual(rank(timing,dict(trial=dict(tier="near")))["winner"],"stock")
        self.assertEqual(rank(timing,dict(trial=dict(tier="byte-matched")))["winner"],"trial")
        timing["arms"]["trial"]["htp"]["spill_fill_buffer_bytes"]+=1
        self.assertEqual(rank(timing,dict(trial=dict(tier="byte-matched")))["winner"],"stock")

    def test_order_needs_locked_frames_and_repeatable_speedup(self):
        from scripts.fidelity_optin import eligible
        row=dict(tier="byte-matched",dataset="set1")
        choice=dict(change_pct=-1.5,p95_change_pct=-1.,wins=4)
        perf={str(i):{} for i in range(11)}
        perf["1x_640"]=choice
        record=dict(perf=perf,validation={i:row for i in range(5)},locked=dict(row,split="final"))
        self.assertTrue(eligible(record))
        choice["wins"]=2
        self.assertFalse(eligible(record))
        choice["wins"]=4
        record["locked"]["dataset"]="other"
        self.assertFalse(eligible(record))
        record["locked"]=None
        self.assertFalse(eligible(record))

    def test_requant_clip_count(self):
        q,clipped=ref.requant(np.array([-1.,0.,255.,256.]),(8,1,0))
        np.testing.assert_array_equal(q,[0.,0.,255.,255.])
        self.assertEqual(clipped,2)

    def test_paired_fp32_reference_gate_and_worst_case(self):
        # Exact schedule gate stays strict even after POLICY_VERSION bump
        self.assertEqual(numbers.POLICY_VERSION, 3)
        self.assertIn("not native NVIDIA", numbers.FP32_REFERENCE_NOTE)

        src = np.full((16, 16, 3), 100, np.uint8)
        fp32_ref = np.full((16, 16, 3), 120, np.uint8)
        # Stock quantized player drifts by +4 vs FP32 reference; candidate drifts only +1 vs FP32 reference
        # (so candidate is +3 closer to FP32, while candidate vs stock differs by MAE=3.0 > experimental LIMIT 0.80).
        stock = np.full((16, 16, 3), 124, np.uint8)
        candidate = np.full((16, 16, 3), 121, np.uint8)

        # Schedule-only gate MUST reject candidate against stock!
        sched_r0, prev_s = numbers.image(src, stock, candidate)
        sched_r1, _ = numbers.image(src, stock, candidate, prev_s)
        self.assertEqual(numbers.screen([sched_r0, sched_r1], False, False), "rejected")

        # Paired arithmetic gate scores BOTH candidate and stock against reconstructed FP32 reference
        p0, prev_p = numbers.paired_reference(src, fp32_ref, stock, candidate, label="f0")
        p1, _ = numbers.paired_reference(src, fp32_ref, stock, candidate, prev=prev_p, label="f1")
        self.assertEqual(p0["closer"], "candidate")
        self.assertLess(p0["delta_mae"], 0)
        self.assertGreater(p0["delta_psnr"], 0)

        rep = validation.paired_report([dict(scene="s0", games=True, history_ok=True, paired_frames=[p0, p1])])
        self.assertEqual(rep["tier"], "closer-to-ref")
        self.assertEqual(rep["wins"], 2)
        self.assertEqual(rep["losses"], 0)
        self.assertEqual(rep["policy"], 3)
        self.assertIn("not native NVIDIA", rep["reference_note"])
        self.assertIsNotNone(rep["worst_case"])

        # Worst-case regression surfacing: frame f2 moves +2 worse than stock while f0,f1 win -> worst_case identifies f2 and rejects
        bad_cand = np.full((16, 16, 3), 126, np.uint8)
        p2, _ = numbers.paired_reference(src, fp32_ref, stock, bad_cand, prev=prev_p, label="f2_worse")
        rep_reg = validation.paired_report([dict(scene="s0", games=True, history_ok=True, paired_frames=[p0, p1, p2])])
        self.assertEqual(rep_reg["worst_case"]["frame"], "f2_worse")
        self.assertGreater(rep_reg["worst_case"]["delta_rms"], 0)
        self.assertEqual(rep_reg["tier"], "rejected")

    def test_preseta_trace_zero_proj_blocks_hook(self):
        from scripts import export_teacher_tiers as tiers
        from scripts import export_teacher_v35_preseta as v35a

        rng = np.random.default_rng(7)
        ws = {
            "head": (rng.standard_normal((32, 4)) * 0.05).astype(np.float32),
            "up39": ((rng.standard_normal((1024, 512)) * 0.01).astype(np.float32), np.ones(512, np.float32)),
            "up70": (np.ones(32, np.float32), np.ones(32, np.float32)),
        }
        for lvl, (_f, _l, c) in enumerate(v35a.ENC_GROUPS):
            ws[f"down{lvl}"] = (rng.standard_normal((c, c * 2)) * 0.01).astype(np.float32)
        for f, _l, _lvl, c in v35a.DEC_GROUPS:
            ws[f"up{f}"] = ((rng.standard_normal((2 * c, c)) * 0.01).astype(np.float32), np.ones(c, np.float32))

        fused = {}
        act_map = {}
        for b, c in v35a.ALL_BLOCKS_C:
            act_map[b] = "sigmul"
            heads = c // 32
            blk = dict(
                ffn_scale=np.ones(c, np.float32),
                attn_scale=np.ones(c, np.float32),
                wq=(rng.standard_normal((c, c)) * 0.02).astype(np.float32),
                wk=(rng.standard_normal((c, c)) * 0.02).astype(np.float32),
                wv=(rng.standard_normal((c, c)) * 0.02).astype(np.float32),
                wproj=(rng.standard_normal((c, c)) * 0.05).astype(np.float32),
                temp=np.ones(heads, np.float32),
            )
            if c != 1024:
                blk["prior"] = np.zeros((heads, 64, 64), np.float32)
            if c in (32, 1024):
                blk["w1"] = np.zeros((c, 8), np.float32)
                blk["w2"] = np.zeros((8, c), np.float32)
            elif c in (64, 128, 256):
                blk["w1"] = np.zeros((c, 8), np.float32)
                blk["w23"] = np.zeros((8, c), np.float32)
            else:
                blk["sa"] = np.zeros((512, 512), np.float32)
                blk["sq0"] = np.zeros((8, 64, 256), np.float32)
                blk["sq2"] = np.zeros((8, 256, 64), np.float32)
                blk["w3"] = np.zeros((512, 512), np.float32)
            fused[b] = blk

        fw, fh = 64, 64
        lvls = tiers.make_levels(fw, fh)
        x0 = (rng.standard_normal((fh, fw, 32)) * 0.2).astype(np.float32)

        cap_base = {"b00_proj_c": None, "b01_proj_c": None, "b70_proj_c": None}
        cap_none = {"b00_proj_c": None, "b01_proj_c": None, "b70_proj_c": None}
        out_base = v35a.trace_pass_fp32_preseta(x0, ws, fused, act_map, lvls, capture=cap_base)
        out_empty = v35a.trace_pass_fp32_preseta(x0, ws, fused, act_map, lvls, capture=cap_none, zero_proj_blocks=())
        np.testing.assert_array_equal(out_base, out_empty)
        self.assertGreater(float(np.abs(cap_base["b00_proj_c"]).max()), 1e-4)
        self.assertGreater(float(np.abs(cap_base["b70_proj_c"]).max()), 1e-4)

        cap_b00 = {"b00_proj_c": None, "b01_proj_c": None, "b70_proj_c": None}
        out_b00 = v35a.trace_pass_fp32_preseta(x0, ws, fused, act_map, lvls, capture=cap_b00, zero_proj_blocks=("b00",))
        self.assertEqual(float(np.abs(cap_b00["b00_proj_c"]).max()), 0.0)
        self.assertGreater(float(np.abs(cap_b00["b70_proj_c"]).max()), 1e-4)
        self.assertGreater(float(np.abs(out_b00 - out_base).max()), 1e-5)

        cap_both = {"b00_proj_c": None, "b01_proj_c": None, "b70_proj_c": None}
        out_both = v35a.trace_pass_fp32_preseta(x0, ws, fused, act_map, lvls, capture=cap_both, zero_proj_blocks={"b00", "b70"})
        self.assertEqual(float(np.abs(cap_both["b00_proj_c"]).max()), 0.0)
        self.assertEqual(float(np.abs(cap_both["b70_proj_c"]).max()), 0.0)
        self.assertGreater(float(np.abs(cap_both["b01_proj_c"]).max()), 1e-4)
        self.assertGreater(float(np.abs(out_both - out_b00).max()), 1e-5)
