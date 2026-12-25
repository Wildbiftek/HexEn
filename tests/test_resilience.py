"""Unit tests for Phase 1 audits (1a, 3a, 4a) and resilience helpers."""
from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parent.parent

from scripts.analyze_resilience_and_thermal import (
    analyze_governor_clock_rows,
    classify_governor_row_cause,
    classify_timeout_streaks,
    scan_results,
)


class ResilienceAuditTests(unittest.TestCase):
    def test_notifications_alone_do_not_confirm_recovery(self):
        from scripts.recovery_window import check_session
        ov = dict(overlap_ever_succeeded=True, overlap_suspended=False,
                  session_dx12_disabled=False, unlock_events=2, unlock_resume_resets=2)
        tail = dict(window_end_s=30, duration_s=10, overlay_presents_ok=50, fresh_corrections=0)
        session = dict(overlap_recovery=ov, npu_recovery=dict(degraded_passthrough=False,
                       status_message="", rebuilds_succeeded=0), renderer_counts=dict(dx12=120),
                       config=dict(hdr_active=True), capture=dict(actual="Window WGC"),
                       dx12_failed=False, final_window=dict(overlay_presents_ok=300, fresh_corrections=80), buckets=[tail])
        with self.assertRaises(ValueError):
            check_session(session, "none")
        tail["fresh_corrections"] = 30
        self.assertEqual(check_session(session, "none")["final_fresh"], 30)
        with self.assertRaises(ValueError):
            check_session(session, "npu")
        ov["overlap_suspended"] = True
        with self.assertRaises(ValueError):
            check_session(session, "none")

    def test_timeout_streaks_detect_ge3(self) -> None:
        events = [
            [1.0, 9.0, True, False, False, False],
            [2.0, 100.0, False, False, True, False],
            [2.1, 100.0, False, False, True, False],
            [2.2, 100.0, False, False, True, False],
            [2.3, 12.0, False, False, False, True],
            [3.0, 100.0, False, False, True, False],
            [3.1, 100.0, False, False, True, False],
        ]
        out = classify_timeout_streaks(events)
        self.assertEqual(out["total_timeouts"], 5)
        self.assertEqual(out["max_streak"], 3)
        self.assertEqual(len(out["streaks_ge_3"]), 1)
        self.assertEqual(out["streaks_ge_3"][0]["start_row"], 1)
        self.assertEqual(out["streaks_ge_3"][0]["end_row"], 3)

    def test_governor_clock_watts_vs_latency_creep(self) -> None:
        # Columns: [tp_ms, log_frames, avg_qnn, cold_qnn, ema_qnn, watts, ac, hot_streak, cap_hz, qnn_ms, base_samples]
        rows = [
            [0.0, 30, 15.0, 15.0, 15.0, 25.0, 1, 0, 0.0, 15.0, 12],
            # Latency creep 18.2 / 15.0 = 1.213 >= 1.18 at 25 W -> Hot due to latency_creep_only
            [2000.0, 30, 18.2, 15.0, 16.6, 25.0, 1, 1, 60.0, 18.2, 12],
            [4000.0, 30, 18.2, 15.0, 18.0, 25.0, 1, 2, 45.0, 18.2, 12],
            # Cool down then enter Warm via watts_only at 40 W
            [10000.0, 30, 15.0, 15.0, 15.2, 25.0, 1, 0, 0.0, 15.0, 12],
            [12000.0, 30, 15.0, 15.0, 15.2, 40.0, 1, 0, 60.0, 15.0, 12],
            # Hot via watts + creep together
            [14000.0, 30, 18.0, 15.0, 17.8, 50.0, 1, 2, 45.0, 18.0, 12],
        ]
        res = analyze_governor_clock_rows(rows)
        self.assertEqual(res["transition_counts"].get("Warm:latency_creep_only"), 1)
        self.assertEqual(res["transition_counts"].get("Hot:latency_creep_only"), 1)
        self.assertEqual(res["transition_counts"].get("Warm:watts_only"), 1)
        self.assertEqual(res["transition_counts"].get("Hot:both"), 1)
        self.assertEqual(classify_governor_row_cause(rows[1], "Warm"), "latency_creep_only")

    def test_scan_results_extracts_dx12_recovery_worker_error_and_gov(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            session = {
                "dx12_failed": True,
                "presentation": "dx12",
                "capture": {"app_exe": "Game.exe", "error": "IDXGIOutputDuplication lost"},
                "counters": {"recovery_events": 2},
                "admission_slow": {
                    "events": [
                        [1.0, 100.0, False, False, True, False],
                        [1.1, 100.0, False, False, True, False],
                        [1.2, 100.0, False, False, True, False],
                    ]
                },
                "hybrid": {
                    "governor_clock": [
                        [0.0, 30, 10.0, 10.0, 10.0, 20.0, 1, 0, 0.0, 10.0, 12],
                        [2000.0, 30, 10.0, 10.0, 11.2, 20.0, 1, 0, 60.0, 10.0, 12],
                    ]
                },
            }
            (root / "sess.json").write_text(json.dumps(session), encoding="utf-8")
            (root / "run.log").write_text("[overlay] Worker error: graphExecute QNN=14001\n", encoding="utf-8")
            out = scan_results(root)
            self.assertEqual(out["audit_1a"]["dx12_failed_count"], 1)
            self.assertEqual(out["audit_1a"]["dx12_failed_cases"][0]["game"], "Game.exe")
            self.assertEqual(out["audit_1a"]["recovery_events_total"], 2)
            self.assertEqual(out["audit_1a"]["admission_slow_streak_ge3_sessions"], 1)
            self.assertGreaterEqual(out["audit_3a_logs"]["worker_error_hits"], 1)
            self.assertGreaterEqual(out["audit_3a_logs"]["qnn_error_hits"], 1)
            self.assertEqual(out["audit_4a"]["transition_totals"].get("Warm:latency_creep_only"), 1)

    def _compile_and_run_cpp(self, name: str) -> None:
        compiler = shutil.which("g++" if os.name == "nt" else "c++")
        if not compiler and os.name == "nt":
            from scripts.run_universal_overlay import COMPILER
            compiler = str(COMPILER) if COMPILER.is_file() else None
        if not compiler:
            self.skipTest("C++17 compiler unavailable")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / (f"{name}.exe" if os.name == "nt" else name)
            flags = ["-static"] if os.name == "nt" else []
            subprocess.run(
                [compiler, "-std=c++17", "-O1", *flags, "-Inative", f"tests/{name}.cpp", "-o", str(exe)],
                cwd=ROOT, check=True, timeout=120,
            )
            subprocess.run([str(exe)], cwd=folder, check=True, timeout=20)

    def test_overlap_recovery_cpp(self) -> None:
        self._compile_and_run_cpp("overlap_recovery")

    def test_vk_recovery_cpp(self) -> None:
        self._compile_and_run_cpp("vk_recovery")

    def test_overlay_verify_vk_recovery(self) -> None:
        exe = ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe"
        model_dir = ROOT / "models" / "dlss5_presetb_unified"
        if not exe.is_file():
            self.skipTest("Overlay executable not built")
        from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
        sdk, _ = resolve_runtime_sdk()
        env = sdk_htp_environment(sdk) if sdk else None
        with tempfile.TemporaryDirectory() as folder:
            out_json = Path(folder) / "vk_rec.json"
            cmd = [str(exe), "--verify-vk-recovery", str(out_json)]
            if (model_dir / "unified_manifest.json").is_file():
                cmd = [str(exe), "--config", str(model_dir), "--verify-vk-recovery", str(out_json)]
            proc = subprocess.run(
                cmd, cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=120,
            )
            rep = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertTrue(rep["ok"], msg=proc.stdout)
            self.assertTrue(rep["timeout_hid_overlay"])
            self.assertTrue(rep["timeout_faulted"])
            self.assertTrue(rep["timeout_kept_dx12_clean"])
            self.assertTrue(rep["device_lost_faulted"])
            self.assertTrue(rep["device_lost_settled_after3"])
            self.assertTrue(rep["present_fail_bounded3"])
            self.assertEqual(rep["present_delays_ms"], [150, 400, 1000])
            self.assertTrue(rep["preset_change_fault_recovered"])
            self.assertTrue(rep["npu_fault_did_not_blame_vk"])
            self.assertTrue(rep["npu_rebuild_concurrent_vk_recovered"])
            self.assertTrue(rep["unlock_cleared_vk"])
            self.assertTrue(rep["resume_cleared_vk"])

    def test_overlay_verify_overlap_recovery(self) -> None:
        exe = ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe"
        if not exe.is_file():
            self.skipTest("Overlay executable not built")
        from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
        sdk, _ = resolve_runtime_sdk()
        env = sdk_htp_environment(sdk) if sdk else None
        with tempfile.TemporaryDirectory() as folder:
            out_json = Path(folder) / "overlap_rec.json"
            proc = subprocess.run(
                [str(exe), "--verify-overlap-recovery", str(out_json)],
                cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=30,
            )
            rep = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertTrue(rep["ok"], msg=proc.stdout)
            self.assertFalse(rep["npu_blamed_dx12"])
            self.assertTrue(rep["single_suspend"])
            self.assertTrue(rep["single_recovered"])
            self.assertLessEqual(rep["retries_executed"], 3)
            self.assertTrue(rep["settled_dx11"])
            self.assertTrue(rep["unlock_cleared"])
            self.assertTrue(rep["resume_cleared"])
            self.assertEqual(rep["outer_delays_ms"], [250, 500, 1000, 2000, 4000, 5000])

    def test_npu_recovery_cpp(self) -> None:
        self._compile_and_run_cpp("npu_recovery")

    def test_overlay_verify_npu_recovery(self) -> None:
        exe = ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe"
        model_dir = ROOT / "models" / "dlss5_presetb_unified"
        if not exe.is_file():
            self.skipTest("Overlay executable not built")
        if not (model_dir / "unified_manifest.json").is_file():
            self.skipTest("Unified model bundle unavailable")
        from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
        sdk, _ = resolve_runtime_sdk()
        env = sdk_htp_environment(sdk) if sdk else None
        out_dir = ROOT / "results" / "locked_resilience" / "1798052000"
        out_dir.mkdir(parents=True, exist_ok=True)
        out_json = out_dir / "step3_npu_verify.json"
        proc = subprocess.run(
            [str(exe), "--config", str(model_dir), "--verify-npu-recovery", str(out_json)],
            cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=240,
        )
        rep = json.loads(out_json.read_text(encoding="utf-8"))
        self.assertTrue(rep["ok"], msg=proc.stdout)
        self.assertTrue(rep["repro_3b_outcome_a"]["flush_rethrew_into_worker_exit"])
        self.assertFalse(rep["repro_3b_outcome_b"]["flush_rethrew"])
        self.assertTrue(rep["repro_3b_outcome_b"]["started_remained_true"])
        self.assertTrue(rep["repro_3b_outcome_b"]["dead_thread_starved_corrections"])
        self.assertTrue(rep["recovery_3c_single"]["recovered_and_cleared_streak"])
        self.assertEqual(rep["recovery_3c_repeat50"]["cycles_completed"], 50)
        self.assertTrue(rep["recovery_3c_repeat50"]["leak_flat"])
        self.assertEqual(rep["recovery_3c_permanent"]["retry_delays_ms"], [500, 1500, 3500])
        self.assertTrue(rep["recovery_3c_permanent"]["degraded_passthrough"])
        self.assertTrue(rep["recovery_reload_and_null_switch"]["reload_recovered_ok"])
        self.assertTrue(rep["recovery_reload_and_null_switch"]["null_switch_ok"])

    def test_stress_family_switches_two(self) -> None:
        exe = ROOT / "results" / "universal_hexagon_overlay" / "universal_hexagon_overlay.exe"
        model_b = ROOT / "models" / "dlss5_presetb_unified"
        model_a = ROOT / "models" / "dlss5_preseta_unified"
        if not exe.is_file():
            self.skipTest("Overlay executable not built")
        if not ((model_b / "unified_manifest.json").is_file() and (model_a / "unified_manifest.json").is_file()):
            self.skipTest("Preset A and Preset B unified bundles required")
        from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
        sdk, _ = resolve_runtime_sdk()
        env = sdk_htp_environment(sdk) if sdk else None
        with tempfile.TemporaryDirectory() as folder:
            out_json = Path(folder) / "switches_2.json"
            proc = subprocess.run(
                [str(exe), "--config", str(model_b), "--stress-family-switches", "2", str(out_json)],
                cwd=ROOT, env=env, capture_output=True, text=True, check=True, timeout=120,
            )
            rep = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertTrue(rep["ok"], msg=proc.stdout)
            self.assertEqual(rep["switches_completed"], 2)
            self.assertEqual(rep["inferences_ok"], 2)


if __name__ == "__main__":
    unittest.main()
