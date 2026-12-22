"""Automated unit tests for HexEn Vulkan LPAC investigation, gating, and packet correlation."""
from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from scripts import collect_scheduler, dx12_packets, preempt_lab, soc_scope


def _sample_icd(*, trans: bool = False) -> dict:
    if trans:
        return {
            "device_name": "Microsoft Direct3D12 (Qualcomm(R) Adreno(TM) X2-90 GPU)",
            "vendor_id": 0x4D534D4F,
            "device_id": 909329968,
            "driver_id": 23,
            "driver_name": "Dozen",
            "driver_info": "Mesa 26.3.0-devel",
            "driver_version": 109060195,
            "api_decoded": "1.2.359",
            "device_uuid": [1] * 16,
            "luid": 77423,
            "icd_kind": "translation_layer",
        }
    return {
        "device_name": "Qualcomm(R) Adreno(TM) X2-90 GPU",
        "vendor_id": 0x5143,
        "device_id": 909329968,
        "driver_id": 8,
        "driver_name": "Qualcomm Technologies Inc. Adreno Vulkan Driver",
        "driver_info": "Driver Build 1.4",
        "driver_version": 2151157760,
        "api_decoded": "1.4.351",
        "device_uuid": [2] * 16,
        "luid": 77423,
        "icd_kind": "native_qualcomm",
    }


def _platform() -> dict:
    return {"cpu": "Snapdragon X2 Elite Extreme", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120}


def _make_arm(
    *,
    p95: float,
    p99: float | None = None,
    round_p95s: list[float] | None = None,
    prio: str = "low",
    cons_rate: float = 65.0,
    prod_rate: float = 55.0,
    cons_ret: float = 100.0,
    prod_ret: float = 100.0,
    denied: bool = False,
    silent: bool = False,
    timeouts: int = 0,
    parity_failed: bool = False,
) -> dict:
    rvals = round_p95s or [p95, p95]
    return {
        "section": "confirmation",
        "rounds": len(rvals),
        "requested_priority": prio,
        "priority_denied": denied,
        "priority_silent_ignore": silent,
        "timeouts": timeouts,
        "device_lost": False,
        "parity_failed": parity_failed,
        "service_delay_p50_ms": p95 * 0.5,
        "service_delay_p95_ms": p95,
        "service_delay_p99_ms": p99 if p99 is not None else p95 * 1.1,
        "completed_probes_per_s": cons_rate,
        "producer_batches_s": prod_rate,
        "consumer_idle_retention_pct": cons_ret,
        "producer_idle_retention_pct": prod_ret,
        "per_round": [
            {"round": idx, "session": 0, "service_delay_p95_ms": v, "service_delay_p99_ms": v * 1.1,
             "completed_probes_per_s": cons_rate, "producer_batches_s": prod_rate}
            for idx, v in enumerate(rvals)
        ],
    }


def _base_lpac_study(*, trace_available: bool = False, trans_icd: bool = False) -> dict:
    return {
        "schema": 1,
        "scope": "unit test LPAC study",
        "installable": False,
        "synthetic_only": True,
        "commit": "test",
        "platform": _platform(),
        "use_vk": True,
        "vk_icd_info": _sample_icd(trans=trans_icd),
        "vk_family_audit": {"async_family": 1, "async_flags": 6, "exact_compute_transfer_no_gfx": True},
        "binaries": {"producer_sha256": "aaa", "consumer_sha256": "bbb"},
        "shader_hashes": {"tests/lpac_matched_cs.comp": "ccc"},
        "priorities_tested": ["low", "medium"],
        "workloads": ["small_compute", "gfx_draw", "matched_cs"],
        "chunk_depth_grid": [[4, 2]],
        "aa_control": {"aa_arm_a_p95_ms": 10.0, "aa_arm_b_p95_ms": 10.2, "max_abs_delta_pct": 2.0},
        "trace": {"etw_available": trace_available, "attribution_status": "correlated" if trace_available else "unresolved_no_etw"},
        "summary": {},
        "comparisons": {},
    }


class LpacSchedulingTests(unittest.TestCase):
    def test_vk_priority_audit_contracts_in_header(self) -> None:
        hdr = (Path(__file__).resolve().parents[1] / "native" / "vk_priority_audit.hpp").read_text(encoding="utf-8")
        self.assertIn("REALTIME global priority is prohibited", hdr)
        self.assertIn("is_exact_ct_no_gfx", hdr)
        self.assertIn("float local_priority = 0.5f;", hdr)
        self.assertIn("is_translation_layer_name", hdr)
        self.assertIn("lpac_candidate", hdr)

    def test_missing_vulkan_headers_graceful(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            self.assertIsNone(preempt_lab.build_vulkan_spv_header(out, None))
            self.assertIsNone(preempt_lab.build_vulkan_spv_header(out, out / "missing_inc"))
            self.assertIsNone(preempt_lab.build_hybrid_replay(out, None))

    def test_rejects_translation_layer_even_same_luid(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            study = _base_lpac_study(trans_icd=True)
            (d / "lpac_study.json").write_text(json.dumps(study), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "native Qualcomm ICD"):
                soc_scope.lpac_report(d)

    def test_starvation_detection_blocks_shortlist(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            med = _make_arm(p95=20.0, prio="medium", prod_rate=50.0, prod_ret=100.0)
            low_starved = _make_arm(p95=5.0, round_p95s=[5.0, 5.1], prio="low", prod_rate=30.0, prod_ret=60.0)
            study = _base_lpac_study()
            study["summary"] = {"conf_gfx_to_async_medium": med, "conf_gfx_to_async_low": low_starved}
            study["comparisons"] = {
                "crit_gfx_to_async_low_vs_med": preempt_lab._compare_lpac_pair(
                    low_starved, med, "conf_gfx_to_async_low", "conf_gfx_to_async_medium"
                )
            }
            (d / "lpac_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = soc_scope.lpac_report(d)
            disp = rep["dispositions"]["crit_gfx_to_async_low_vs_med"]
            self.assertTrue(disp["starvation"])
            self.assertEqual(disp["disposition"], "starvation")
            self.assertEqual(rep["routing_verdict"], "starvation_artifact")
            self.assertEqual(rep["shortlist"], [])
            self.assertFalse(rep["installable"])

    def test_lpac_like_routing_passes_gates_but_never_installable(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            g2a_med = _make_arm(p95=20.0, round_p95s=[20.0, 20.4], prio="medium")
            g2a_low = _make_arm(p95=12.0, round_p95s=[12.0, 12.1], prio="low", cons_ret=99.0, prod_ret=98.0)
            a2g_med = _make_arm(p95=10.0, prio="medium")
            a2g_low = _make_arm(p95=9.8, round_p95s=[9.7, 9.9], prio="low", prod_ret=97.5)
            c2a_med = _make_arm(p95=10.0, prio="medium")
            c2a_low = _make_arm(p95=13.0, round_p95s=[13.0, 13.1], prio="low")
            vg_med = _make_arm(p95=20.0, round_p95s=[20.0, 20.2], prio="medium")
            vg_low = _make_arm(p95=19.8, round_p95s=[19.8, 20.0], prio="low")

            study = _base_lpac_study()
            study["summary"] = {
                "conf_gfx_to_async_medium": g2a_med, "conf_gfx_to_async_low": g2a_low,
                "conf_async_to_gfx_medium": a2g_med, "conf_async_to_gfx_low": a2g_low,
                "conf_cs_to_async_medium": c2a_med, "conf_cs_to_async_low": c2a_low,
                "conf_gfx_to_vkgfx_medium": vg_med, "conf_gfx_to_vkgfx_low": vg_low,
            }
            study["comparisons"] = preempt_lab._build_lpac_comparisons(study["summary"])
            (d / "lpac_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = soc_scope.lpac_report(d)
            self.assertEqual(rep["routing_verdict"], "lpac_like_independent_compute")
            self.assertIn("crit_gfx_to_async_low_vs_med", rep["shortlist"])
            self.assertFalse(rep["installable"])
            self.assertFalse(rep["promotion_allowed"])
            with self.assertRaisesRegex(ValueError, "non-installable"):
                soc_scope.validate_graphics_report(rep)

    def test_denied_silent_ignore_and_legacy_unknown_priority(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            med = _make_arm(p95=20.0, prio="medium")
            denied = _make_arm(p95=12.0, prio="low", denied=True)
            silent = _make_arm(p95=12.0, prio="low", silent=True)
            legacy = _make_arm(p95=12.0, prio=None)
            study = _base_lpac_study()
            study["summary"] = {
                "conf_gfx_to_async_medium": med,
                "conf_gfx_to_async_low": denied,
                "scr_async_to_gfx_medium": med,
                "scr_async_to_gfx_low": silent,
                "legacy_arm": legacy,
            }
            study["comparisons"] = {
                "denied_arm": preempt_lab._compare_lpac_pair(denied, med, "conf_gfx_to_async_low", "conf_gfx_to_async_medium"),
                "silent_arm": preempt_lab._compare_lpac_pair(silent, med, "scr_async_to_gfx_low", "scr_async_to_gfx_medium"),
            }
            (d / "lpac_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = soc_scope.lpac_report(d)
            self.assertIn("priority_denied", rep["dispositions"]["denied_arm"]["rejections"])
            self.assertIn("priority_silent_ignore", rep["dispositions"]["silent_arm"]["rejections"])
            self.assertEqual(rep["dispositions"]["legacy_arm"]["requested_priority"], "unknown")
            self.assertEqual(rep["dispositions"]["legacy_arm"]["disposition"], "legacy_unknown_priority")

    def test_cache_key_separation_traced_vs_untraced_and_priorities(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d1, d2, d3 = Path(tmp) / "a", Path(tmp) / "b", Path(tmp) / "c"
            for p in (d1, d2, d3):
                p.mkdir()
            s1 = _base_lpac_study(trace_available=False)
            s2 = _base_lpac_study(trace_available=True)
            s3 = _base_lpac_study(trace_available=False)
            s3["priorities_tested"] = ["default", "low", "medium", "high"]
            (d1 / "lpac_study.json").write_text(json.dumps(s1), encoding="utf-8")
            (d2 / "lpac_study.json").write_text(json.dumps(s2), encoding="utf-8")
            (d3 / "lpac_study.json").write_text(json.dumps(s3), encoding="utf-8")
            k1 = soc_scope.lpac_report(d1)["key"]
            k2 = soc_scope.lpac_report(d2)["key"]
            k3 = soc_scope.lpac_report(d3)["key"]
            self.assertNotEqual(k1, k2)
            self.assertNotEqual(k1, k3)

    def test_missing_trace_and_strict_packet_correlation(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cons_csv = root / "cons.csv"
            # Two valid probes at 10-12ms and 30-32ms (hz = 10_000 -> 10 ticks/ms)
            cons_csv.write_text(
                "seq,submit_qpc,submit_after_qpc,gpu_start_qpc,gpu_end_qpc,fence_wake_qpc,"
                "gpu_ts0,gpu_ts1,cal_dev,cal_qpc,cal_max_dev_ns,submit_overhead_ms,"
                "observed_service_delay_ms,gpu_exec_ms,cpu_fence_wait_ms,timed_out\n"
                "1,100,101,110,120,125,0,0,0,0,0,0.1,1.0,1.0,2.5,0\n"
                "2,300,301,310,320,325,0,0,0,0,0,0.1,1.0,1.0,2.5,0\n"
                "3,500,501,510,520,525,0,0,0,0,0,0.1,1.0,1.0,2.5,0\n",
                encoding="utf-8",
            )
            missing_rep = dx12_packets.correlate_lpac_pair(None, None, cons_csv, 1001, 2002, 10000)
            self.assertFalse(missing_rep["trace_available"])
            self.assertEqual(missing_rep["attribution_status"], "unresolved_no_etw")
            self.assertEqual(missing_rep["total_probes"], 3)
            self.assertEqual(missing_rep["coverage_pct"], 0.0)

            # Build synthetic DxgKrnl trace:
            # - probe 1 matches 1 packet uniquely on Node 2, overlapping producer packet on Node 0
            # - probe 2 matches 2 overlapping packets (ambiguous!)
            # - probe 3 has 0 packets (unmatched!)
            etw_csv = root / "etw.csv"
            etw_csv.write_text(
                "start,10000,50,0\n"
                "90,1001,1,30,5,0,0\n"
                "102,2002,1,30,9,0,2\n"
                # Producer packet PID 1001 ctx 5 seq 1: [95..125] (9.5ms..12.5ms)
                "95,1001,1,178,5,1,0\n"
                "98,1001,0,175,5,1,0\n"
                "124,1001,0,176,5,1,0\n"
                "126,1001,0,180,5,1,0\n"
                # Consumer probe 1 unique packet PID 2002 ctx 9 seq 1: q=102, d=107, s=122, ret=124
                "102,2002,1,178,9,1,0\n"
                "107,2002,0,175,9,1,0\n"
                "122,2002,0,176,9,1,0\n"
                "124,2002,0,180,9,1,0\n"
                # Consumer probe 2 ambiguous (2 matching packets)
                "301,2002,1,178,9,2,0\n"
                "304,2002,0,175,9,2,0\n"
                "323,2002,0,176,9,2,0\n"
                "324,2002,0,180,9,2,0\n"
                "302,2002,1,178,9,3,0\n"
                "305,2002,0,175,9,3,0\n"
                "322,2002,0,176,9,3,0\n"
                "324,2002,0,180,9,3,0\n"
                "end,0,0,0,0,0\n",
                encoding="utf-8",
            )
            corr = dx12_packets.correlate_lpac_pair(etw_csv, None, cons_csv, 1001, 2002, 10000)
            self.assertTrue(corr["trace_available"])
            self.assertEqual(corr["matched"], 1)
            self.assertEqual(corr["ambiguous"], 1)
            self.assertEqual(corr["unmatched"], 1)
            self.assertEqual(corr["nodes_by_pid"]["1001"], [0])
            self.assertEqual(corr["nodes_by_pid"]["2002"], [2])
            self.assertEqual(corr["attribution_status"], "distinct_wddm_nodes_observed")
            self.assertGreater(corr["concurrent_dma_overlap_ms"], 1.0)

    def test_sparse_contended_vs_relative_starvation_and_ci_zero_cross(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            # Sparse probe under contention: idle ret 78% for BOTH med & low, prod_ret=99%,
            # oscillating signs + CI spanning zero -> must NOT trigger false starvation!
            med = _make_arm(p95=10.0, round_p95s=[8.0, 12.0, 9.0, 11.0], prio="medium",
                            cons_rate=48.0, prod_rate=55.0, cons_ret=78.0, prod_ret=99.0)
            low_osc = _make_arm(p95=9.0, round_p95s=[11.0, 8.5, 11.5, 7.5], prio="low",
                                cons_rate=48.5, prod_rate=54.8, cons_ret=78.8, prod_ret=98.8)
            low_cons_starved = _make_arm(p95=5.0, round_p95s=[5.0, 5.1, 5.0, 5.1], prio="low",
                                         cons_rate=30.0, prod_rate=55.0, cons_ret=48.0, prod_ret=99.0)
            study = _base_lpac_study()
            study["summary"] = {
                "conf_gfx_to_vkgfx_medium": med,
                "conf_gfx_to_vkgfx_low": low_osc,
                "conf_gfx_to_async_medium": med,
                "conf_gfx_to_async_low": low_osc,
            }
            study["comparisons"] = {
                "ctrl_gfx_to_vkgfx_low_vs_med": preempt_lab._compare_lpac_pair(
                    low_osc, med, "conf_gfx_to_vkgfx_low", "conf_gfx_to_vkgfx_medium"
                ),
                "crit_gfx_to_async_low_vs_med": preempt_lab._compare_lpac_pair(
                    low_osc, med, "conf_gfx_to_async_low", "conf_gfx_to_async_medium"
                ),
                "cons_rel_starved": preempt_lab._compare_lpac_pair(
                    low_cons_starved, med, "low_cons_starved", "conf_gfx_to_async_medium"
                ),
            }
            (d / "lpac_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = soc_scope.lpac_report(d)
            self.assertNotEqual(rep["dispositions"]["ctrl_gfx_to_vkgfx_low_vs_med"]["disposition"], "starvation")
            self.assertEqual(rep["routing_verdict"], "no_routing_change_detected")
            self.assertEqual(rep["dispositions"]["cons_rel_starved"]["disposition"], "starvation")

    def test_gpuview_etl_plan_non_elevated_safe(self) -> None:
        with mock.patch.object(collect_scheduler, "is_elevated", return_value=False), \
             mock.patch.object(collect_scheduler.shutil, "which", return_value="wpr.exe"):
            with collect_scheduler.gpuview_etl(Path("results/scheduler/mock.etl")) as plan:
                self.assertFalse(plan["captured"])
                self.assertEqual(plan["reason"], "elevation_required")
                self.assertIn("wpr.exe -start GPU", plan["commands"]["start"])


if __name__ == "__main__":
    unittest.main()
