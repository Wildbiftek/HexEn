"""Synthetic profiler and normalization checks. No accelerator, bundles or SDK needed."""
import copy
import json
from pathlib import Path
import tempfile
import unittest

from scripts import npu_norm, v81_profile as vp, v81_trace as vt, qk_campaign
from scripts import tune_npu_strips as q
try:
    from .test_tune_npu_strips import fixture
except ImportError:
    from test_tune_npu_strips import fixture


class Profiling(unittest.TestCase):
    def test_partial_zero_nested_and_malformed_events(self):
        with tempfile.TemporaryDirectory() as folder:
            path=Path(folder)/"events.csv"
            ops=[dict(name="b00_qn0",type="L2Norm"),dict(name="b00_kn0",type="L2Norm")]
            def read(total,a,b,tail=""):
                path.write_text(f"""0,EXECUTE,90,US,BACKEND,ROOT,RPC (execute) time
0,EXECUTE,{total},CYCLES,BACKEND,ROOT,Accelerator (execute) time (cycles)
0,EXECUTE,{a},CYCLES,BACKEND,SUB-EVENT,b00_qn0:OpId_10 (cycles)
0,EXECUTE,{b},CYCLES,BACKEND,SUB-EVENT,b00_kn0:OpId_13 (cycles)
"""+tail)
                return vp.parse_events(path,ops)
            x=read(7,2,3,"0,EXECUTE,2,CYCLES,BACKEND,SUB-EVENT,Input OpId_1 (cycles)\n")
            self.assertTrue(x["usable"])
            self.assertEqual(x["operator_cycles"],{"L2Norm":5})
            self.assertEqual(x["total_cycles"],7)
            for r in [read(0,0,0),read(8,2,3),read(7,2,5,"0,EXECUTE,2,CYCLES,BACKEND,SUB-EVENT,extra\n")]:
                self.assertFalse(r["usable"])
                self.assertIsNone(r["site_cycles"])
            self.assertIsNone(read(7,7,0)["site_cycles"]["b00_kn0"])
            for tail in ["0,EXECUTE,5,CYCLES,BACKEND,SUB-EVENT,b00_kn0:OpId_12 (cycles)\n",
                         "0,EXECUTE,1,US,BACKEND,ROOT,RPC (execute) time\n"]:
                with self.assertRaises(ValueError):
                    read(7,2,5,tail)
            with self.assertRaises(ValueError):
                read(10,-1,11)

    def test_trace_overlap_and_corrupt_tables(self):
        coverage=vt.coverage({"HVX":[(2,7),(3,8)],"DMA":[(1,4),(9,11)]})
        self.assertEqual(coverage,{"HVX":4,"DMA":3,"DMA+HVX":2,"idle":1})
        with self.assertRaises(ValueError):
            vt.coverage({"DMA":[(5,1)]})
        valid=[{"name":"µs","v":[1]*400000},{"name":"last"}]
        blob=json.dumps({"table":{"data":valid}},ensure_ascii=False).encode()
        self.assertEqual(list(vt.rows(blob,"table")),valid)
        with self.assertRaises(ValueError):
            list(vt.rows(blob[:320],"table"))
        with self.assertRaises(ValueError):
            vt.aggregate(blob,"unmatched")

    def test_normalization_workers_are_distinct_and_exclude_idle(self):
        x=vt.normalization_overlap([(512,0,4),(513,2,6),(512,10,12),(512,1,3)])
        self.assertEqual(x["busy_cycles"],8)
        self.assertEqual(x["mean_active"],1.25)
        self.assertEqual(x["parallel_cycles"],{1:6,2:2})
        with self.assertRaises(ValueError):
            vt.normalization_overlap([])

    def test_norm_deltas_keep_missing_labels_unknown(self):
        before=dict(path=30,instances=2,busy_cycles=90,mean_active=6,shapes={"a":2})
        after=dict(path=70,instances=1,busy_cycles=125,mean_active=2,shapes={"b":1})
        first,missing,added=vt.norm_changes({"q":before,"a":before},{"q":after,"z":after})
        self.assertEqual(first["status"],"changed pieces")
        self.assertEqual((first["path_delta"],first["worker_delta"]),(40,-4))
        self.assertIsNone(missing["path_delta"])
        self.assertIsNone(added["busy_delta"])

    def test_rank_path_cycles_only_for_matched_trace(self):
        summary=dict(key="same",norms={"b00_qn0":{"path":4},"b00_kn0":{"path":0}})
        report=dict(usable=True,key="same",trace={"id":1})
        self.assertEqual(vt.norm_counters(summary,report)["site_cycles"],{"b00_qn0":4,"b00_kn0":None})
        for bad in [dict(key="other"),dict(usable=False),dict(trace=None)]:
            with self.assertRaises(ValueError):
                vt.norm_counters(summary,dict(report,**bad))

    def test_campaign_keeps_spill_and_tail_gates(self):
        from scripts.qk_results import decide
        stock=[dict(median=100,p95=105)]*4
        fast=[dict(median=90,p95=95)]*4
        self.assertEqual(decide(stock,fast,200,200,True)["decision"],"diagnostic pass only")
        self.assertIn("spill",decide(stock,fast,200,201,True)["decision"])
        self.assertIn("output",decide(stock,fast,200,200,False)["decision"])
        self.assertIn("p95",decide(stock,[dict(median=90,p95=110)]*4,200,200,True)["decision"])
        with self.assertRaises(ValueError):
            decide(stock,fast[:-1],200,200,True)

    def test_tuner_uses_compiled_priority_and_only_times_exact_trials(self):
        from contextlib import ExitStack, redirect_stdout
        from io import StringIO
        from types import SimpleNamespace
        from unittest.mock import patch

        def profile(home, trace):
            self.assertFalse(trace)
            return vp.HOME/home.name, dict(
                usable=True, identity=dict(sdk="test",tools={},input="x",parser="p",schema=1),
                output_sha="different" if home.name.startswith("fold") else "exact",
                clean=dict(name="g",blob=dict(spillFillBufferSize=42)),trace=None,
                operator_cycles={"L2Norm":4},total_cycles=10,key=home.name,positive=1,
                source_count=2,site_cycles={"b00_qn0":2,"b00_kn0":2})

        timed=[]
        def measure(exe,env,home,*args):
            timed.append(home.name)
            return dict(median_ms=10,p95_ms=11,npu_mj=None,soc_mj=None,pattern_sha256="a")

        with ExitStack() as stack:
            root=Path(stack.enter_context(tempfile.TemporaryDirectory()))
            stack.enter_context(redirect_stdout(StringIO()))
            args=SimpleNamespace(output=root/"search",norm_budget=2,seed_control=False,
                decoder_bands=False,fusion=False,ffn=False,list=False,sdk_htp=True,optrace=False,
                profile=False,jobs=1,compile_only=False,frames_list=None,runs=20,rounds=4,stage_winner=False)
            for name,value in {
                "nrprobe.dependency_check.resolve_runtime_sdk":(root,None),
                "nrprobe.dependency_check.sdk_htp_environment":{},
                "scripts.convert_dlss5_weights.ensure_unified_compiler":None,
                "scripts.benchmark_sustained_session.sample_system_telemetry_once":{},
                "scripts.npu_ffn.liveness":{"peak":{"graph":{"bytes":42,"at":"test"}}},
            }.items():
                stack.enter_context(patch(name,return_value=value))
            for name,value in dict(graph_info=dict(name="g",field=[24,40],strips={}),
                                   source_key="hash",load_graph=norm_fixture(),
                                   features=[b"test"],infer=["raw"]).items():
                stack.enter_context(patch.object(q,name,return_value=value))
            stack.enter_context(patch.object(q,"compile_trial",side_effect=lambda *a:
                dict(rows={"b00":[3]},spill_bytes=42,nodes=42)))
            stack.enter_context(patch.object(q,"measure",side_effect=measure))
            stack.enter_context(patch.object(vp,"profile",side_effect=profile))
            result=q.tune(args,"b512",root/"bundle")
            self.assertEqual(result["timing_pick"],"stock")
            self.assertEqual(result["norm_ranking"],[dict(block="b00",cycles=4)])
            self.assertEqual(result["trials"]["fold64-b00"]["rejected"],["diagnostic output mismatch"])
            self.assertCountEqual(timed,["stock","early-b00"]*4)

    def test_no_profile_mixup(self):
        a=dict(usable=True,identity=dict(sdk="old",tools={},input="x",parser="p",schema=1),
               output_sha="a",clean=dict(name="g",blob=dict(spillFillBufferSize=42)),trace=None,
               operator_cycles={"L2Norm":4},total_cycles=10,key="k",positive=1,source_count=2)
        b=copy.deepcopy(a)
        b["operator_cycles"]={"L2Norm":0}
        self.assertIsNone(vp.comparison(a,b,vp.HOME)["operator_delta"]["L2Norm"])
        for key in ("sdk","input","parser","tools","schema"):
            bad=copy.deepcopy(b)
            bad["identity"][key]="different"
            with self.assertRaises(ValueError):
                vp.comparison(a,bad,vp.HOME)
        with self.assertRaises(ValueError):
            vp.comparison(a,dict(b,output_sha="bad"),vp.HOME)


def norm_fixture():
    n,t=fixture()
    head=[]
    for k,letter in enumerate("qk"):
        t[k][1]="0"
        raw=t[k].copy()
        raw[0]="b00_"+letter+"_c"
        raw[4:6]=["0.03125","67"]
        t.append(raw)
        head.append(dict(name=raw[0],type="Conv2d",inputs=[2],outputs=[len(t)-1],params=[]))
        head.append(dict(name="b00_"+letter+"n0",type="L2Norm",inputs=[len(t)-1],outputs=[k],
                         params=[dict(name="axis",value=3,kind="uint"),
                                 dict(name="epsilon",value=1e-6,kind="float")]))
    return head+n,t


class Normalization(unittest.TestCase):
    def test_reject_unproved_layouts(self):
        for condition in ("axis","fanout","scale","stride","batched","pad","partial","per-axis"):
            n,t=norm_fixture()
            axes={}
            if condition=="axis": n[1]["params"][0]["value"]=2
            if condition=="fanout": n[-1]["inputs"].append(0)
            if condition=="scale": t[n[4]["outputs"][0]][4]="0.1"
            if condition=="stride": n[4]["params"][0]["values"][5]=2
            if condition=="batched": t[0][7]="2"
            if condition=="pad": n[4]["type"]="Pad"
            if condition=="partial": n[-1]["inputs"].pop()
            if condition=="per-axis": axes[t[0][0]]={}
            with self.subTest(condition=condition),self.assertRaises(ValueError):
                npu_norm.rewrite(n,t,{"b00":"packed"},axes)
        n,t=norm_fixture()
        with self.assertRaises(ValueError):
            npu_norm.rewrite(n,t,{"b00":"fold128"},{})
        self.assertEqual(qk_campaign.treatment(328,"balanced")["b02"],10)
        self.assertEqual(qk_campaign.treatment(328,"balanced")["b04"],11)
        with self.assertRaises(ValueError):
            qk_campaign.treatment(320,"balanced")

    def test_norm_priority(self):
        n,t=norm_fixture()
        counters={"usable":True,"site_cycles":{"b00_qn0":120,"b00_kn0":130}}
        ranking=npu_norm.prioritize(n,t,counters)
        self.assertEqual(ranking,[dict(block="b00",cycles=250)])
        self.assertEqual(len(npu_norm.plans(ranking,3)),4)
        with self.assertRaises(ValueError):
            npu_norm.plans(npu_norm.prioritize(n,t,None),1)

    def test_actual_rewrite_keeps_independent_c32_vectors(self):
        import numpy as np
        for mode in ("fold64","packed","early"):
            n,t=norm_fixture()
            npu_norm.rewrite(n,t,{"b00":mode},{})
            rng=np.random.default_rng(44)
            values={}
            def norm(x):
                return np.rint(x/np.maximum(1e-6,np.linalg.norm(x,axis=-1,keepdims=True))/.25+13).clip(0,65535)
            for op in n:
                name=op["name"]
                out=op["outputs"][0]
                if op["type"]=="Conv2d":
                    x=rng.integers(0,65536,size=(1,40,24,32)).astype("f")
                    x[0,0,0]=67
                    x[0,23,23]=0
                    x[0,24,0]=65535
                    values[out]=(x-67)*.03125
                    values[name]=norm(values[out])
                elif not op["inputs"] or op["inputs"][0] not in values:
                    continue
                else:
                    x=values[op["inputs"][0]]
                    if op["type"]=="L2Norm": values[out]=norm(x)
                    elif op["type"]=="Reshape": values[out]=x.reshape(tuple(map(int,t[out][7:-1])))
                    elif op["type"]=="Transpose": values[out]=x.transpose(op["params"][0]["values"])
                    elif op["type"]=="StridedSlice":
                        bounds=op["params"][0]["values"]
                        values[out]=x[tuple(slice(*bounds[i:i+3]) for i in range(0,12,3))]
                    if name.endswith(("qr2","kr2")):
                        wanted=values["b00_"+name[-3]+"_c"]
                        expected=wanted.reshape(5,8,3,8,32).transpose(0,2,1,3,4).reshape(1,15,64,32)
                        expected=expected[:,:9] if "s0_" in name else expected[:,9:]
                        np.testing.assert_array_equal(values[out],expected)
            self.assertEqual(sum(o["name"].endswith(("qr2","kr2")) for o in n),4)
