"""Unit tests for R23 autotuner unification: soc_scope R23 reports, --slack-eco, and --gpu-load."""
from __future__ import annotations

from contextlib import redirect_stdout
from dataclasses import asdict
import io
import json
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from scripts import soc_scope, tune_pipeline as pipeline

ROOT = Path(__file__).resolve().parents[1]
SOC_DIR = ROOT / "results" / "soc"


def _sample_manifest() -> dict:
    return {
        "presets": [
            {"id": "1x_320", "pass1": "320", "is_2x": False},
            {"id": "1x_384", "pass1": "384", "is_2x": False},
            {"id": "2x_320_384", "pass1": "320", "pass2": "384", "is_2x": True},
        ],
        "graphs": [
            {"name": "320", "valid": [320, 200]},
            {"name": "384", "valid": [384, 240]},
        ],
    }


def _inframe_summary(*, include_platform: bool = True, go: bool = True, windowed: bool = True) -> dict:
    doc = {
        "schema": 1,
        "item": "3a_inframe_dx12_fixture",
        "installable": False,
        "groups": 8,
        "loops": 320,
        "seconds": 12,
        "verify": {"verify_ok": True, "nonfinite": 0},
        "offscreen_series": {
            "offscreen": True,
            "round_gates": {
                "round_0": {
                    "go": go,
                    "added_frame_p95_ms": 1.461 if go else 3.4,
                    "added_total_gpu_p95_ms": 1.377 if go else 3.1,
                    "reconstruct_gpu_p95_ms": 0.726,
                    "timeouts": 0,
                },
                "round_1": {
                    "go": True,
                    "added_frame_p95_ms": 0.742,
                    "added_total_gpu_p95_ms": 0.818,
                    "reconstruct_gpu_p95_ms": 0.724,
                    "timeouts": 0,
                },
            },
            "all_rounds_go": go,
        },
        "windowed_series": (
            {
                "offscreen": False,
                "round_gates": {
                    "round_0": {
                        "go": True,
                        "added_frame_p95_ms": 0.861,
                        "added_total_gpu_p95_ms": 0.793,
                        "reconstruct_gpu_p95_ms": 0.730,
                        "timeouts": 0,
                    }
                },
                "all_rounds_go": True,
            }
            if windowed
            else None
        ),
    }
    if include_platform:
        doc["platform"] = {"cpu": "Snapdragon X2 Elite Extreme", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120}
    return doc


class AutotunerR23Tests(unittest.TestCase):
    def test_capability_report_exposes_hags_queue_groupings_and_dyn_priority(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            cap = {
                "schema": 1,
                "installable": False,
                "platform": {"cpu": "X2E", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120},
                "dxgi_d3d12": {
                    "adapter": {"name": "Qualcomm(R) Adreno(TM) X2-90 GPU", "luid": 77423},
                    "dxgi_preemption": {"graphics_name": "DMA_BUFFER_BOUNDARY", "compute_name": "DMA_BUFFER_BOUNDARY"},
                    "d3d12": {
                        "queues": [{"type_name": "DIRECT"}],
                        "hags": {"present": True, "raw_dword": 2, "status": "enabled"},
                        "hardware_scheduling_queue_groupings": {"feature_id": 60, "hr": "0x00000000", "supported": True, "compute_queues_per_3d_queue": 0},
                        "dynamic_global_priority": {"any_elevated_non_realtime_applied": False, "device9_hr": "0x00000000"},
                    },
                },
                "vulkan": [],
            }
            (d / "capability_report.json").write_text(json.dumps(cap), encoding="utf-8")
            rep = soc_scope.capability_report(d)
            caps = rep["capabilities"]
            self.assertEqual(caps["d3d12_hags"]["status"], "enabled")
            self.assertEqual(caps["d3d12_queue_groupings"]["compute_queues_per_3d_queue"], 0)
            self.assertFalse(caps["d3d12_dynamic_global_priority"]["any_elevated_non_realtime_applied"])
            self.assertFalse(rep["installable"])
            self.assertFalse(caps["vulkan_native_present"])

    def test_inframe_report_and_cache_routing(self) -> None:
        created_keys: list[str] = []
        try:
            with tempfile.TemporaryDirectory() as tmp:
                d1 = Path(tmp) / "with_plat"
                d2 = Path(tmp) / "no_plat"
                d_bad = Path(tmp) / "bad_other"
                for d in (d1, d2, d_bad):
                    d.mkdir()
                (d1 / "summary.json").write_text(json.dumps(_inframe_summary(include_platform=True, go=True)), encoding="utf-8")
                rep1 = soc_scope.inframe_report(d1)
                self.assertEqual(rep1["kind"], "inframe_report")
                self.assertTrue(rep1["verify_ok"])
                self.assertTrue(rep1["all_go"])
                self.assertEqual(rep1["offscreen"]["worst_added_frame_p95_ms"], 1.461)
                self.assertEqual(rep1["windowed"]["rounds"], 1)
                self.assertFalse(rep1["installable"])
                self.assertFalse(rep1["promotion_allowed"])
                self.assertTrue(rep1["synthetic_only"])

                (d2 / "summary.json").write_text(json.dumps(_inframe_summary(include_platform=False, go=False, windowed=False)), encoding="utf-8")
                with patch("scripts.soc_scope.platform_key", return_value={"cpu": "Mock", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120}):
                    rep2 = soc_scope.inframe_report(d2)
                    self.assertFalse(rep2["all_go"])
                    self.assertIsNone(rep2["windowed"])
                    cached = soc_scope.cache(d2)
                    created_keys.append(cached["key"])
                    self.assertEqual(cached["kind"], "inframe_report")

                # Non-inframe summary.json falls through to screen() rather than misrouting to inframe_report
                (d_bad / "summary.json").write_text(json.dumps({"samples": []}), encoding="utf-8")
                with self.assertRaises(FileNotFoundError):
                    soc_scope.cache(d_bad)
        finally:
            for k in created_keys:
                (SOC_DIR / f"{k}.json").unlink(missing_ok=True)

    def test_summarize_soc_cache_prints_r22_r23_and_unlocked_pace_cmd(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            soc = root / "soc"
            ghome = root / "ghome"
            soc.mkdir()
            (soc / "cap.json").write_text(json.dumps({
                "kind": "capability_report",
                "installable": False,
                "platform": {"os_build": 28000, "primary_hz": 120, "ac": 1},
                "capabilities": {
                    "vulkan_native": {"api_decoded": "1.4.351"},
                    "vulkan_translation_layers": [{}],
                    "d3d12_hags": {"status": "enabled"},
                    "d3d12_queue_groupings": {"compute_queues_per_3d_queue": 0},
                    "d3d12_dynamic_global_priority": {"any_elevated_non_realtime_applied": False},
                },
            }), encoding="utf-8")
            (soc / "vkc.json").write_text(json.dumps({
                "kind": "vk_contention_report",
                "installable": False,
                "platform": {"os_build": 28000, "primary_hz": 120, "ac": 1},
                "d3d11_external_host_transfer": False,
                "pdh_engines": {"vk-async": {}, "vk-dozen-async": {}},
            }), encoding="utf-8")
            (soc / "inf.json").write_text(json.dumps({
                "kind": "inframe_report",
                "installable": False,
                "platform": {"os_build": 28000, "primary_hz": 120, "ac": 1},
                "groups": 8,
                "verify_ok": True,
                "all_go": True,
                "offscreen": {"worst_added_frame_p95_ms": 1.461},
            }), encoding="utf-8")

            buf = io.StringIO()
            with redirect_stdout(buf):
                pipeline._summarize_soc_cache(soc, ghome)
            out = buf.getvalue()
            self.assertIn("[capability_report]", out)
            self.assertIn("hags=enabled qgrp=0 dynprio=False", out)
            self.assertIn("[vk_contention_report]", out)
            self.assertIn("d3d11_host_xfer=False dozen_diag=True", out)
            self.assertIn("[inframe_report]", out)
            self.assertIn("groups=8 verify_ok=True all_go=True worst_added_p95=1.461ms", out)
            self.assertIn("--arms off dx12-direct-clock-blit dx12-direct-clock-overlap", out)

    def test_slack_eco_arm_candidates_measure_baseline_and_install_guard(self) -> None:
        old_arm = pipeline.Arm(**{"preset": "1x_384", "mode": "async", "pair": "off", "center": 60, "threads": 8, "motion": True, "cap": 0, "deadline": 0})
        self.assertFalse(old_arm.slack_eco)
        self.assertEqual(old_arm.label(), "1x_384-async-off-local-8t")
        slack_arm = pipeline.Arm("2x_320_384", "async", motion=True, slack_eco=True)
        self.assertEqual(slack_arm.label(), "2x_320_384-async-off-local-slack-8t")

        manifest = _sample_manifest()
        args = pipeline.parser().parse_args(["--presets", "2x_320_384", "--mode", "both", "--strategies", "off", "--slack-eco", "both"])
        arms = list(pipeline.candidates(manifest, args))
        async_arms = [a for a in arms if a.mode == "async"]
        sync_arms = [a for a in arms if a.mode == "sync"]
        self.assertEqual({a.slack_eco for a in async_arms}, {False, True})
        self.assertEqual({a.slack_eco for a in sync_arms}, {False})

        # _pick_stock_baseline must only match same slack_eco
        def make_eligible(pair: str, slack_val: bool, err: float, mj: float) -> dict:
            arm_dict = asdict(pipeline.Arm("2x_320_384", "async", pair=pair, motion=True, slack_eco=slack_val))
            return {"arm": arm_dict, "error": err, "age": 40.0, "mj": mj, "score": 1.0}

        off_false = make_eligible("off", False, 1.0, 200.0)
        off_true = make_eligible("off", True, 1.0, 180.0)
        bal_true = make_eligible("balanced", True, 1.02, 179.0)
        self.assertIs(pipeline._pick_stock_baseline(bal_true, [off_false, off_true, bal_true]), off_true)

        # measure() appends --slack-eco and verifies top-level slack_eco
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            listing = tdir / "frames.txt"
            ref = tdir / "reference.bgra"
            listing.write_text("", encoding="utf-8")
            ref.write_bytes(b"")
            seen_cmds: list[list[str]] = []

            def fake_launch(cmd, *, emit_slack: bool):
                seen_cmds.append(list(cmd))
                (tdir / "session.json").write_text(json.dumps({
                    "pipeline_key": "k1",
                    "slack_eco": emit_slack,
                    "config": {
                        "preset": "2x_320_384",
                        "sync_mode": False,
                        "boost": 1.0,
                        "foveation": {"pair": "off", "width": 60},
                        "foveated_preset": "",
                        "local_motion": True,
                        "npu_deadline_hz": 0,
                        "max_npu_hz": 0,
                        "temporal_reprojection": False,
                        "native_mode": False,
                    },
                    "overall": {
                        "overlay_presents_ok": 100,
                        "game_fps_avg": 24.0,
                        "fresh_corrections_per_s": 24.0,
                        "correction_age_p95_ms": 40.0,
                        "qnn_ms_med": 15.0,
                        "qnn_ms_p95": 16.0,
                        "suppressed_edits": 0,
                    },
                    "live_stages_ms": {"rejections": {}},
                    "process_cpu": {"ms_per_fresh_effect": 2.0},
                    "fidelity": {"samples": 100, "center": 1.0, "rim": 1.0, "temporal": 1.0},
                    "async_handoff": {"pan_mode": "off"},
                }), encoding="utf-8")

            class _Sampler:
                def snapshot_samples(self):
                    return []

            m_args = pipeline.parser().parse_args(["--presets", "2x_320_384"])
            with patch("scripts.benchmark_sustained_session.correction_energy", return_value={"rails": {"SOC": {"source": "PDH", "gross_mj_per_fresh": 100.0}}}):
                res = pipeline.measure(slack_arm, m_args, listing, ref, lambda c: fake_launch(c, emit_slack=True), _Sampler())
                self.assertIn("--slack-eco", seen_cmds[-1])
                self.assertTrue(res["arm"]["slack_eco"])
                with self.assertRaisesRegex(ValueError, "differed from request"):
                    pipeline.measure(slack_arm, m_args, listing, ref, lambda c: fake_launch(c, emit_slack=False), _Sampler())

            # install() refuses slack_eco settings or rows, and strips slack_eco on normal install
            base_settings = vars(pipeline.parser().parse_args([]))
            normal_row = {
                "arm": asdict(pipeline.Arm("1x_384", "async")),
                "age": 35.0,
                "rounds": 2,
                "eligible": True,
                "rail": "SOC",
                "worst_qnn_p95": 10.0,
                "tradeoff": {},
            }
            with self.assertRaisesRegex(ValueError, "Slack-eco"):
                pipeline.install(dict(key="100", ac=1, settings={**base_settings, "slack_eco": "on"}, rows=[normal_row]), tdir)
            with self.assertRaisesRegex(ValueError, "Slack-eco"):
                pipeline.install(dict(key="100", ac=1, settings=base_settings, rows=[{**normal_row, "arm": asdict(slack_arm)}]), tdir)

            pipeline.install(dict(key="100", ac=1, settings=base_settings, rows=[normal_row]), tdir)
            installed = json.loads((tdir / "100.json").read_text(encoding="utf-8"))
            self.assertNotIn("slack_eco", installed["rows"][0])

    def test_gpu_load_cli_validation_cmd_and_context(self) -> None:
        exe = Path("pulse_mock.exe")
        a_uncapped = pipeline.parser().parse_args(["--gpu-load", "--gpu-load-chunks", "4"])
        self.assertEqual(
            pipeline._build_gpu_load_cmd(exe, a_uncapped, 13.0),
            ["pulse_mock.exe", "--mode", "dx12-gfx", "--depth", "2", "--chunks", "4", "--seconds", "19"],
        )
        a_coop = pipeline.parser().parse_args(["--gpu-load", "--gpu-load-chunks", "4", "--gpu-load-rate", "45", "--gpu-load-window", "2"])
        self.assertEqual(
            pipeline._build_gpu_load_cmd(exe, a_coop, 5.0),
            ["pulse_mock.exe", "--mode", "dx12-gfx", "--depth", "2", "--chunks", "4", "--seconds", "11", "--cooperative", "--window", "2", "--rate", "45"],
        )

        # CLI main() validation rejects bad bounds and installable combinations
        bad_argvs = [
            (["--gpu-load", "--install"], "cannot be installed"),
            (["--slack-eco", "on", "--install"], "cannot be installed"),
            (["--slack-eco", "on", "--mode", "sync"], "async"),
            (["--gpu-load", "--gpu-load-chunks", "5"], "divide 32"),
            (["--gpu-load", "--gpu-load-rate", "-1"], "gpu-load-rate"),
            (["--gpu-load", "--gpu-load-rate", "241"], "gpu-load-rate"),
            (["--gpu-load", "--gpu-load-window", "9"], "gpu-load-window"),
            (["--gpu-load", "--seconds", "50", "--warmup", "5"], "warmup \\+ seconds"),
        ]
        for argv, pat in bad_argvs:
            with patch("sys.argv", ["tune_pipeline.py", *argv]), self.assertRaisesRegex(ValueError, pat):
                pipeline.main()

        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            base_settings = vars(pipeline.parser().parse_args([]))
            row = {"arm": asdict(pipeline.Arm("1x_384", "async")), "age": 35.0, "rounds": 2, "eligible": True, "rail": "SOC", "worst_qnn_p95": 10.0, "tradeoff": {}}
            with self.assertRaisesRegex(ValueError, "GPU-contended"):
                pipeline.install(dict(key="100", ac=1, settings={**base_settings, "gpu_load": True}, rows=[row]), tdir)
            with self.assertRaisesRegex(ValueError, "non-installable"):
                pipeline.install(dict(key="100", ac=1, installable=False, settings=base_settings, rows=[row]), tdir)

        # Mock _gpu_load_context READY + JSON parsing + error termination
        class _MockProc:
            def __init__(self, ready: bytes, payload: bytes, rc: int = 0):
                self.stdout = io.BytesIO(ready)
                self._payload = payload
                self.returncode = rc
                self.killed = False
                self._polled = None

            def __enter__(self):
                return self

            def __exit__(self, *exc):
                return False

            def poll(self):
                return self._polled

            def kill(self):
                self.killed = True
                self._polled = -9

            def wait(self):
                self._polled = self.returncode
                return self.returncode

            def communicate(self, timeout=None):
                self._polled = self.returncode
                return self._payload, None

        good_payload = json.dumps({
            "mode": "dx12-gfx", "chunks": 4, "rate": 45, "window": 2, "cooperative": True,
            "batches": 450, "batches_per_s": 45.01, "achieved_duty_pct": 89.2, "timeouts": 0,
            "checksum": 123456, "checksum_verified": True, "start_qpc": 1000, "end_qpc": 11000, "hz": 1000,
        }).encode("utf-8")
        with patch("subprocess.Popen", return_value=_MockProc(b"READY 99 1000 1000\n", good_payload)):
            with pipeline._gpu_load_context(exe, a_coop, 5.0) as info:
                self.assertEqual(info, {})
            self.assertAlmostEqual(info["batches_per_s"], 45.01, places=2)
            self.assertEqual(info["window"], 2)
            pipeline._attach_gpu_coverage(info, [2000, 9000], 1000)
            self.assertTrue(info["covered_window"])

        # Body exception kills active producer cleanly
        err_proc = _MockProc(b"READY 99 1000 1000\n", good_payload)
        with patch("subprocess.Popen", return_value=err_proc):
            with self.assertRaisesRegex(RuntimeError, "overlay boom"):
                with pipeline._gpu_load_context(exe, a_coop, 5.0):
                    raise RuntimeError("overlay boom")
        self.assertTrue(err_proc.killed)


if __name__ == "__main__":
    unittest.main()
