"""No model or target desktop required."""
import unittest
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import numpy as np
from scripts import pace_qk, pace_contention, pace_dx11


class PaceTests(unittest.TestCase):
    def test_cooperative_budget_and_band_ownership(self):
        from scripts.run_universal_overlay import COMPILER
        compiler = COMPILER if COMPILER.is_file() else shutil.which("c++")
        # The Windows runner's generic clang++ can lag its installed MSVC STL.
        # Prefer MinGW's matched compiler and headers for this host-only test.
        if os.name == "nt" and not os.environ.get("HEXEN_CXX") and COMPILER.stem.lower() == "clang++":
            compiler = shutil.which("g++") or compiler
        if not compiler:
            self.skipTest("No native C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / ("budget.exe" if os.name == "nt" else "budget")
            flags = ["-static", "-DNOMINMAX"] if os.name == "nt" else ["-pthread"]
            subprocess.run([compiler, "-std=c++17", "-O2", *flags,
                            Path(__file__).with_name("shared_budget.cpp"), "-o", exe], check=True)
            subprocess.run([exe], check=True, timeout=30)

    def test_full_rows_keep_every_vector_and_encoding(self):
        for mode,h,w in [("half",144,256),("inner",36,64),("inner",72,128)]:
            tag="b01_qn0" if mode=="half" else "b09_kn2"
            ts=[[name,"0","16","0",s,z,"4","1",str(h),str(w),"32","-"]
                for name,s,z in [("raw",".01","32222"),(tag,".002","32768")]]
            nodes=[dict(name=tag,type="L2Norm",inputs=[0],outputs=[1],
                        params=[dict(name="axis",value=3),dict(name="epsilon",value=1e-6)])]
            with self.assertRaises(ValueError):
                pace_qk.split_norms(nodes,ts,{tag:[]},mode)
            self.assertEqual(pace_qk.split_norms(nodes,ts,{},mode),1)
            x=np.arange(h*w*32).reshape(1,h,w,32)
            parts=[]
            for i in (0,2):
                cut,norm=nodes[i:i+2]
                raw,=cut["outputs"]
                result,=norm["outputs"]
                self.assertEqual(ts[raw][1:7],ts[0][1:7])
                self.assertEqual(ts[result][1:7],ts[1][1:7])
                self.assertEqual(norm["inputs"],[raw])
                self.assertEqual(norm["params"][1]["value"],1e-6)
                r=cut["params"][0]["values"]
                parts.append(x[tuple(slice(*r[j:j+3]) for j in range(0,12,3))])
            self.assertEqual(nodes[-1]["outputs"],[1])
            np.testing.assert_array_equal(x,np.concatenate(parts,axis=1))

    def test_x64_timings_exclude_launch(self):
        raw="0 43620 5\n"+"".join(f"{i/100} {10 if i<50 else 3}\n" for i in range(401))
        r=pace_contention.analyze(raw.encode(),4)
        self.assertEqual(r["task_p99"],3)
        self.assertEqual(r["task_miss_pct"],0)
        with self.assertRaises(ValueError):
            pace_contention.analyze(raw.encode(),8)

    def test_present_gaps(self):
        stamps=[i/100 for i in range(31)]+[.34]
        a=pace_dx11.intervals(stamps)
        self.assertEqual(a["target_over25"],1)
        self.assertAlmostEqual(a["target_p99"],40)
        with self.assertRaises(ValueError):
            pace_dx11.intervals(stamps+[.34])
