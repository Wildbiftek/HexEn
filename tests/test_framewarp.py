"""Generated fixtures only. The deployed overlay never depends on the QCOM lab."""
import os
from pathlib import Path
import tempfile
import unittest

import numpy as np

from scripts import framewarp as fw


class FramewarpTests(unittest.TestCase):
    def test_no_future_input(self):
        frames, target = fw.scene("pan", 128, 120)
        self.assertEqual(frames.shape, (3, 120, 128, 4))
        for case in ("stop", "reverse"):
            past, future = fw.scene(case, 128, 120)
            np.testing.assert_array_equal(frames, past)
            self.assertGreater(fw.error(target, future), .1)
        self.assertLess(frames.min(), 0)
        self.assertGreater(frames.max(), 1)
        np.testing.assert_array_equal(target, np.roll(frames[-1], (-2, 2), (0, 1)))

    def test_regional_motion_reference(self):
        for kind in ("fractional","rotation","parallax","small","reverse"):
            frames,target=fw.regional_scene(kind,384,216)
            self.assertEqual(frames.shape,(3,216,384,4))
            self.assertEqual(target.dtype,np.float16)
            self.assertGreater(fw.error(frames[-1],target),.01)
            np.testing.assert_array_equal(frames[-1,24:84,40:260],target[24:84,40:260])
            for method in ("field","adaptive","field-single"):
                with self.assertRaises(ValueError):
                    fw.predict(frames,method=method,scale=4)

    def test_filter_scope_and_driver_guard(self):
        frames,_=fw.scene("pan",128,120)
        for method,cubic in (("gather",0),("field",4),("field",-2)):
            with self.assertRaises(ValueError):
                fw.predict(frames,method=method,cubic=cubic)
        from scripts.vulkan_ext_lab import flow_study
        from unittest.mock import patch
        import subprocess
        with tempfile.TemporaryDirectory() as folder, patch("scripts.vulkan_ext_lab.subprocess.run") as run:
            result=flow_study(None,None,Path(folder),1,skip=True)
            self.assertEqual(result["status"],"skipped")
            run.assert_not_called()
            run.return_value=subprocess.CompletedProcess([],3,'{"failed_stage":"execute"}',"timeout")
            result=flow_study(None,None,Path(folder),1)
            self.assertEqual(result["status"],"fence_failed")
            self.assertEqual(result["diagnostic"]["failed_stage"],"execute")
            run.assert_called_once()

    def test_area_filter_rejects_wrong_extent_and_invalid_values(self):
        import json
        from unittest.mock import patch
        from scripts.vulkan_ext_lab import qualify_box
        with tempfile.TemporaryDirectory() as folder, patch("scripts.vulkan_ext_lab.subprocess.check_output") as run:
            def execute(cmd, **kwargs):
                h=int(cmd[-1])
                return json.dumps({"box_filter":dict(dispatched=True,dst_size=[round(h*1.6),h],
                    timing_ms=dict(n=24,p50=.25),box_mae=[0]*3,box_max=[0]*3,area_model_mae=[0]*3,four_tap_mae=[1]*3)}).encode()
            run.side_effect=execute
            self.assertEqual(len(qualify_box(None,Path(folder))),5)
            run.side_effect=None
            row=json.loads(execute(["192"]))["box_filter"]
            for change in (dict(dst_size=[320,192]),dict(box_max=[0,1,-1]),dict(dispatched=False)):
                run.return_value=json.dumps(dict(box_filter=dict(row,**change))).encode()
                with self.assertRaises(RuntimeError):
                    qualify_box(None,Path(folder))

    def test_no_invalid_gpu_work(self):
        frames, _ = fw.scene("pan", 128, 120)
        for bad in (frames[:2], frames[..., :3], frames.astype("f"), frames[:, :95]):
            with self.assertRaises(ValueError):
                fw.predict(bad)
        for options in (dict(method="adaptive",bounded=True),dict(method="field",cubic=1,bounded=True),
                        dict(lead=1.1), dict(lead=float("nan")), dict(scale=3), dict(method="other"),
                        dict(prior_ratio=float("nan")), dict(prior_ratio=.49), dict(prior_ratio=2.01),
                        dict(prior_ratio=1.5,scale=4)):
            with self.assertRaises(ValueError):
                fw.predict(frames, **options)
        with self.assertRaises(ValueError):
            fw.predict(frames,method="hierarchy",scale=4)
        frames[0, 0, 0, 2] = np.inf
        with self.assertRaises(ValueError):
            fw.predict(frames)

    def test_stream_file_guards(self):
        with tempfile.TemporaryDirectory() as root:
            src = Path(root) / "source.raw"
            dst = Path(root) / "result.raw"
            frames, _ = fw.scene("pan", 128, 120)
            frames[:2].tofile(src)
            with self.assertRaises(ValueError):
                fw.stream_file(src, dst, 128, 120)
            frames.tofile(src)
            for method in ("field","adaptive","field-single","hierarchy"):
                with self.assertRaises(ValueError):
                    fw.stream_file(src,dst,128,120,method=method,scale=4)
            with self.assertRaises(ValueError):
                fw.stream_file(src, src, 128, 120)
            frames[2, 0, 0, 0] = np.nan
            frames.tofile(src)
            with self.assertRaises(ValueError):
                fw.stream_file(src, dst, 128, 120)
            self.assertFalse(dst.exists())

    def test_missing_power_is_not_zero(self):
        with self.assertRaises(RuntimeError):
            fw.measure_energy([], {"loop_ms": [0, 10000]})

    @unittest.skipUnless(os.environ.get("HEXEN_TEST_QCOM_FRAMEWARP") == "1", "needs Adreno and Vulkan tools")
    def test_silicon(self):
        fw.build()
        scores = fw.qualify()
        self.assertEqual(scores["stream"]["gpu"]["n"], 7)
        edges=fw.edge_check(4)
        self.assertEqual(edges["bounded"]["ringing"],0)
        self.assertLessEqual(edges["bounded"]["mae"],edges["linear"]["mae"]+.0001)
        regional=fw.qualify_field()
        for kind in ("fractional","rotation","parallax","small","reverse"):
            self.assertLess(regional[kind]["field"],.8*regional[kind]["gather"])
        for kind in ("occlusion","hud"):
            self.assertLessEqual(regional[kind]["field"],regional[kind]["gather"]+.0001)
        wide = fw.qualify_hierarchy()
        for step in range(9,17):
            row = wide[f"step-{step}-{step}"]
            self.assertLess(row["wide"], .1*row["hold"])
