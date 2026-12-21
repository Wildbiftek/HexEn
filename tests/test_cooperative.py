"""Weight-free scheduling and telemetry gates."""
import json
import tempfile
import unittest
from pathlib import Path

from scripts.soc_scope import cache, confirmation, fingerprint, hybrid_report, lane_report, rank
from scripts.vulkan_producer import SYNC_GROUPS, identity


class CooperativeTests(unittest.TestCase):
    def report(self):
        rows=[]
        for i in (0,1):
            for policy in ("base","short"):
                rows.append(dict(scene=policy,trial=i,ready_ms=10 if policy=="base" else 8,
                                 fresh=30,age_ms=31,displayed_fps=60,target_fps=60,target_p99_ms=18,
                                 gap_p99_ms=22,dropped=0,timeouts=0,soc_w=25,
                                 dispatches_s=88,pulse_fps=59))
        return dict(samples=rows,common_mode=True,summary={"base":{},"short":{}})

    def test_pair(self):
        report=self.report()
        self.assertEqual(rank(report,"base")["winner"],"short")
        for k,v in dict(ready_ms=9.6,fresh=27,age_ms=36,target_fps=56,target_p99_ms=22,
                        gap_p99_ms=27,dropped=3,timeouts=1,soc_w=28,pulse_fps=56,
                        dispatches_s=80,displayed_fps=0).items():
            with self.subTest(k=k):
                report=self.report()
                report["samples"][-1][k]=v
                self.assertIsNone(rank(report,"base")["winner"])

    def test_incomplete(self):
        for reason in ("duplicate","unpaired","mixed"):
            report=self.report()
            if reason=="duplicate":
                report["samples"].append(report["samples"][0])
            elif reason=="unpaired":
                report["samples"].pop()
            else:
                report["common_mode"]=False
            with self.assertRaises(ValueError):
                rank(report,"base")

    def test_device(self):
        with self.assertRaises(ValueError):
            identity("vk-main-one",[1,2,1,6,99])
        with self.assertRaises(ValueError):
            identity("vk-async-one",[1,2,1,3,99])
        with self.assertRaises(ValueError):
            identity("vk-async-one",[1,2,1,6,-1])
        device=identity("vk-async-one",[1,2,1,6,99])
        scope=dict(device=device,ac=1,primary_hz=120)
        for other in (dict(scope,ac=0),dict(scope,primary_hz=60),
                      dict(scope,device=dict(device,driver=4))):
            self.assertNotEqual(fingerprint(scope),fingerprint(other))

    def test_confirmation(self):
        scope=dict(platform={"ac":1},binaries={"vk":"abc"},candidates=["vk-async-fence","vk-async-one"])
        report=dict(scope=scope,winner=dict(main=None))
        report["winner"]["async"]="vk-async-one"
        self.assertEqual(confirmation(report,"async",{"ac":1},"abc"),"vk-async-one")
        for lane,ac,digest in (("main",1,"abc"),("async",0,"abc"),("async",1,"stale")):
            with self.assertRaises(ValueError):
                confirmation(report,lane,{"ac":ac},digest)

    def test_queue_screen(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)
            data=dict(platform=dict(ac=1,primary_hz=120),sync_study=True,vulkan_key=[1,2,99])
            (root/"comparison.json").write_text(json.dumps(data))
            t=1
            for i,order in enumerate((SYNC_GROUPS,SYNC_GROUPS[::-1])):
                for name in order:
                    main=name.startswith("vk-main-")
                    vk=identity(name,[1,2,0 if main else 1,3 if main else 6,99])
                    lanes={k:dict(n=40,p99=12,p95=8 if name.endswith("-deep") else 10)
                           for k in ("direct","compute","copy")}
                    count=90 if name.endswith("four-deep") and i else 100
                    row=dict(start=t,end=t+500,hz=100,batches=count,busy=lanes,vulkan=vk)
                    path=root/f"{i}-{name}.json"
                    path.write_text(json.dumps(row))
                    t+=600
            report=lane_report(root)
            self.assertEqual(report["winner"]["main"],"vk-main-two-deep")
            self.assertFalse(report["installable"])
            self.assertIn("producer throughput",report["rejections"]["vk-async-four-deep"])
            row["vulkan"]["checksum"]=100
            path.write_text(json.dumps(row))
            with self.assertRaises(ValueError):
                lane_report(root)

    def test_hybrid_screen(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory)
            order=["baseline","min16float","refine_hoist","refine_coarse_fine","dirty_skip",
                   "uma_custom_wb","dx11_baseline","dx11_dynamic"]
            families={
                "reconstruct":{"control":"baseline","candidates":["min16float"]},
                "refine":{"control":"baseline","candidates":["refine_hoist","refine_coarse_fine"]},
                "dx12_upload":{"control":"baseline","candidates":["dirty_skip"]},
                "dx12_uma":{"control":"baseline","candidates":["uma_custom_wb"]},
                "dx11_upload":{"control":"dx11_baseline","candidates":["dx11_dynamic"]},
            }
            meta=dict(schema=1,platform=dict(ac=1,primary_hz=120),contention=False,rounds=2,
                      order=order,families=families,
                      exact_arms=["refine_hoist","dirty_skip","uma_custom_wb","dx11_dynamic"])
            (root/"hybrid_study.json").write_text(json.dumps(meta))
            t=10
            caps=dict(uma=True,cache_coherent_uma=True,min_precision_16bit=True)
            for r in range(2):
                for arm in (order[::-1] if r else order):
                    rec=0.80 if arm=="min16float" else 1.15
                    ref=0.14 if arm=="refine_coarse_fine" else (0.195 if arm=="refine_hoist" else 0.20)
                    up_mean=0.10 if arm=="dirty_skip" else 0.18
                    row=dict(
                        arm=arm,caps=caps,start=t,end=t+50,hz=100,
                        metrics=dict(
                            reconstruct_ms=dict(p50=rec,p95=rec+0.1),
                            refine_motion_ms=dict(p50=ref,p95=ref+0.05),
                            upload_ms=dict(mean=up_mean,p50=0.18),
                            total_gpu_ms=dict(p50=1.2 if arm=="dx11_dynamic" else 1.5),
                            poll_unpack_us=dict(p50=80.0 if arm=="uma_custom_wb" else 150.0),
                            pack_upload_us=dict(mean=40.0 if arm=="dirty_skip" else 90.0,p50=90.0),
                        ),
                        parity=dict(
                            zero_edit_identity_diffs=0,nonfinite_count=0,
                            reconstruct_max_abs_err=0.002 if arm=="min16float" else 0.0,
                            reconstruct_mean_abs_err=0.0001 if arm=="min16float" else 0.0,
                            flow_exact_match_pct=96.0 if arm=="refine_coarse_fine" else 100.0,
                            flow_max_abs_err=1.0 if arm=="refine_coarse_fine" else 0.0,
                            readback_diff_bytes=0,
                        ),
                    )
                    path=root/f"{r}-{arm}.json"
                    path.write_text(json.dumps(row))
                    t+=100
            report=hybrid_report(root)
            self.assertFalse(report["installable"])
            self.assertEqual(report["winner"]["reconstruct"],"min16float")
            self.assertEqual(report["winner"]["refine"],"refine_coarse_fine")
            self.assertEqual(report["winner"]["dx12_upload"],"dirty_skip")
            self.assertEqual(report["winner"]["dx12_uma"],"uma_custom_wb")
            self.assertIsNone(report["winner"]["dx11_upload"])
            self.assertTrue(report["rejections"]["refine:refine_hoist"])
            # Broken identity must reject even a huge speedup
            row=json.loads((root/"1-min16float.json").read_text())
            row["parity"]["zero_edit_identity_diffs"]=1
            (root/"1-min16float.json").write_text(json.dumps(row))
            bad=hybrid_report(root)
            self.assertIsNone(bad["winner"]["reconstruct"])
            self.assertIn("pixel or readback integrity",bad["rejections"]["reconstruct:min16float"])
            # cache(root) routes cleanly to hybrid_report
            cached=cache(root)
            self.assertEqual(cached["key"],bad["key"])
            (Path(__file__).resolve().parents[1]/"results"/"soc"/f"{bad['key']}.json").unlink(missing_ok=True)
