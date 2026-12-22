"""Deterministic tests for HexEn r19 GPU scheduling, capabilities, Vulkan ICDs, packet attribution, and GPU-HTP slot rings."""
from __future__ import annotations

import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOC_DIR = ROOT / "results" / "soc"

from scripts.dx12_packets import (
    attribute_stalls,
    classify_preemption,
    intersection_duration,
    packet_spans,
    union_duration,
)
from scripts.soc_scope import (
    bridge_report,
    cache,
    capability_report,
    graphics_profile_key,
    install_graphics_profile,
    preempt_report,
    rollback_graphics_profile,
    validate_graphics_report,
    vulkan_ext_report,
)


def _valid_scope(**overrides):
    scope = {
        "title": "TestGame.exe",
        "capture_route": "Window WGC",
        "dimensions": "2880x1800",
        "refresh_hz": 120,
        "hdr": True,
        "adapter_luid": 77423,
        "icd": "Qualcomm Technologies Inc. Adreno Vulkan Driver",
        "icd_kind": "native_qualcomm",
        "driver": "32.0.181.0",
        "renderer": "DX12 Overlap",
        "schedule": "overlap2",
        "ac": 1,
        "model_passes": "2x_320_384",
        "motion": "Local",
        "cadence": "full",
        "qairt_version": "2.53.0.0",
        "fastrpc_version": "heap25",
        "allocator_version": "rpcmem_ion_v1",
        "tensor_layout": "1x224x384x32->1x224x384x4_u16",
        "requested_priority_raw": 0,
        "actual_priority_raw": 0,
        "elevated_priority": False,
    }
    scope.update(overrides)
    return scope


def _valid_live_report(**overrides):
    rep = {
        "installable": True,
        "live_qualified": True,
        "synthetic_only": False,
        "elevated_priority": False,
        "headroom_cap": False,
        "priority_denied": False,
        "priority_silent_ignore": False,
        "rounds": 2,
        "scope": _valid_scope(),
        "policy": {"renderer": "DX12 Overlap", "schedule": "overlap2"},
        "metrics": {
            "capture_ready_p95_ms": 48.2,
            "display_gap_p99_ms": 17.1,
            "fresh_corrections_s": 54.5,
            "regression": False,
        },
    }
    rep.update(overrides)
    return rep


class GpuSchedulingR19Tests(unittest.TestCase):
    def test_capability_isolates_native_qualcomm_from_translation_layers(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            cap = {
                "schema": 1,
                "installable": False,
                "platform": {"cpu": "X2E", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120},
                "dxgi_d3d12": {
                    "adapter": {"name": "Qualcomm(R) Adreno(TM) X2-90 GPU", "luid": 77423},
                    "dxgi_preemption": {"graphics_name": "DMA_BUFFER_BOUNDARY", "compute_name": "DMA_BUFFER_BOUNDARY"},
                    "d3d12": {"queues": [], "dynamic_global_priority": {"headers_present": False}},
                },
                "vulkan": [
                    {
                        "name": "Microsoft Direct3D12 (Qualcomm(R) Adreno(TM) X2-90 GPU)",
                        "luid": 77423,
                        "vendor": 1297040209,
                        "api_decoded": "1.2.359",
                        "driver": 109060195,
                        "icd_kind": "translation_layer",
                        "driver_properties": {"driver_name": "Dozen"},
                        "advertised": {"VK_KHR_global_priority": False},
                    },
                    {
                        "name": "Qualcomm(R) Adreno(TM) X2-90 GPU",
                        "luid": 77423,
                        "vendor": 20803,
                        "api_decoded": "1.4.351",
                        "driver": 2151157760,
                        "icd_kind": "native_qualcomm",
                        "driver_properties": {"driver_name": "Qualcomm Technologies Inc. Adreno Vulkan Driver"},
                        "advertised": {"VK_KHR_global_priority": True, "VK_QCOM_tile_memory_heap": True},
                    },
                ],
                "optical_flow": {"session": True},
                "status": {"video_caps_probe": 0, "vulkan_surface_probe": 0},
            }
            (folder / "capability_report.json").write_text(json.dumps(cap), encoding="utf-8")
            rep = capability_report(folder)
            self.assertFalse(rep["installable"])
            self.assertTrue(rep["capabilities"]["vulkan_native_present"])
            self.assertEqual(rep["capabilities"]["vulkan_native"]["api_decoded"], "1.4.351")
            self.assertEqual(len(rep["capabilities"]["vulkan_translation_layers"]), 1)
            self.assertEqual(rep["capabilities"]["vulkan_translation_layers"][0]["driver_name"], "Dozen")

            # If only Dozen is present on the same LUID, vulkan_native_present must remain False
            cap["vulkan"] = [cap["vulkan"][0]]
            (folder / "capability_report.json").write_text(json.dumps(cap), encoding="utf-8")
            rep2 = capability_report(folder)
            self.assertFalse(rep2["capabilities"]["vulkan_native_present"])
            self.assertIsNone(rep2["capabilities"]["vulkan_native"])

    def test_preempt_report_rejects_denial_silent_ignore_starvation_timeout(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            base = {
                "service_delay_p95_ms": 10.0,
                "service_delay_p99_ms": 14.0,
                "producer_batches_s": 56.0,
                "timeouts": 0,
                "priority_denied": False,
                "priority_silent_ignore": False,
            }
            study = {
                "schema": 1,
                "platform": {"cpu": "X2E", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120},
                "rounds": 2,
                "seconds": 2.5,
                "binaries": {"producer_sha256": "aaa", "consumer_sha256": "bbb"},
                "summary": {
                    "idle": {},
                    "granularity": {},
                    "priority": {
                        "gfx_load_dx12_direct_normal_marker": dict(base),
                        "gfx_load_dx12_direct_high_marker": {**base, "priority_denied": True, "service_delay_p95_ms": 4.0},
                        "gfx_load_dx12_compute_normal_marker": dict(base),
                        "gfx_load_dx12_compute_high_marker": {**base, "priority_silent_ignore": True, "service_delay_p95_ms": 4.0},
                        "gfx_load_vk_gfx_medium_marker": dict(base),
                        "gfx_load_vk_gfx_high_marker": {**base, "service_delay_p95_ms": 4.0, "producer_batches_s": 40.0},
                        "gfx_load_vk_async_medium_marker": dict(base),
                        "gfx_load_vk_async_high_marker": {**base, "timeouts": 1, "service_delay_p95_ms": 4.0},
                    },
                    "headroom": {},
                },
            }
            (folder / "preempt_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = preempt_report(folder)
            self.assertFalse(rep["installable"])
            self.assertTrue(rep["elevated_priority"])
            self.assertTrue(rep["synthetic_only"])
            pcmp = rep["comparisons"]["priority"]
            self.assertIn("priority_denied", pcmp["dx12_direct_high_marker"]["rejections"])
            self.assertIn("priority_silent_ignore", pcmp["dx12_compute_high_marker"]["rejections"])
            self.assertIn("producer_starvation", pcmp["vk_gfx_global_high_dx12_load"]["rejections"])
            self.assertIn("timeout", pcmp["vk_async_global_high_dx12_load"]["rejections"])
            for v in pcmp.values():
                self.assertFalse(v["qualified_elevated_lab_win"])

    def test_hard_non_promotion_into_auto(self):
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)
            self.assertTrue(validate_graphics_report(_valid_live_report()))

            bad_cases = [
                dict(installable=False),
                dict(synthetic_only=True),
                dict(elevated_priority=True),
                dict(headroom_cap=True),
                dict(live_qualified=False),
                dict(rounds=1),
                dict(priority_denied=True),
                dict(priority_silent_ignore=True),
                dict(scope=_valid_scope(icd_kind="translation_layer")),
                dict(scope=_valid_scope(requested_priority_raw=512, actual_priority_raw=256)),
                dict(scope=_valid_scope(elevated_priority=True)),
                dict(scope=_valid_scope(driver="")),
                dict(metrics={**_valid_live_report()["metrics"], "regression": True}),
                dict(metrics={**_valid_live_report()["metrics"], "display_gap_p99_ms": 0}),
            ]
            for idx, patch in enumerate(bad_cases):
                with self.subTest(case=idx):
                    rep = _valid_live_report(**patch)
                    with self.assertRaises(ValueError):
                        install_graphics_profile(rep, home=home)

    def test_profile_key_invalidation_atomic_install_and_rollback(self):
        with tempfile.TemporaryDirectory() as tmp:
            home = Path(tmp)
            k0 = graphics_profile_key(_valid_scope())
            for field, val in (
                ("adapter_luid", 99999),
                ("driver", "33.0.100.0"),
                ("qairt_version", "2.54.0.0"),
                ("fastrpc_version", "heap0"),
                ("allocator_version", "rpcmem_v2"),
                ("tensor_layout", "1x256x448x32"),
                ("hdr", False),
                ("refresh_hz", 60),
                ("ac", 0),
                ("renderer", "Vulkan"),
                ("schedule", "adaptive2"),
            ):
                self.assertNotEqual(k0, graphics_profile_key(_valid_scope(**{field: val})), msg=f"key must change with {field}")

            r1 = _valid_live_report(policy={"renderer": "DX12 Overlap", "tag": "v1"})
            p1 = install_graphics_profile(r1, home=home)
            self.assertTrue(p1.is_file())
            v1_bytes = p1.read_bytes()

            r2 = _valid_live_report(policy={"renderer": "DX12 Overlap", "tag": "v2"})
            p2 = install_graphics_profile(r2, home=home)
            self.assertEqual(p1, p2)
            self.assertTrue(p1.with_suffix(".json.bak").is_file())
            self.assertNotEqual(v1_bytes, p1.read_bytes())

            restored = rollback_graphics_profile(k0, home=home)
            self.assertEqual(restored.read_bytes(), v1_bytes)
            with self.assertRaises(ValueError):
                rollback_graphics_profile("../bad", home=home)

    def test_dx12_packets_preemptions_unions_and_stall_buckets(self):
        # 2-slice preempted packet
        evs = [(1.0, 178, 0), (10.0, 175, 0), (14.0, 176, 1), (20.0, 175, 0), (25.0, 176, 0), (26.0, 180, 0)]
        sp = packet_spans(evs)
        self.assertIsNotNone(sp)
        self.assertEqual(sp["preemptions"], 1)
        self.assertEqual(len(sp["spans"]), 2)

        # Missing trailer / duplicate 178 / out-of-order / wrong preempt flag
        self.assertIsNone(packet_spans([(1.0, 178, 0), (10.0, 175, 0), (14.0, 176, 1)]))
        self.assertIsNone(packet_spans([(1.0, 178, 0), (2.0, 178, 0), (10.0, 175, 0), (14.0, 176, 0), (15.0, 180, 0)]))
        self.assertIsNone(packet_spans([(1.0, 178, 0), (10.0, 175, 0), (14.0, 176, 0), (20.0, 175, 0), (25.0, 176, 0), (26.0, 180, 0)]))

        # Interval union and intersection (no double counting)
        self.assertAlmostEqual(union_duration([(0.0, 10.0), (5.0, 15.0), (20.0, 22.0)]), 17.0)
        self.assertAlmostEqual(intersection_duration([(0.0, 10.0)], [(3.0, 7.0), (6.0, 12.0)]), 7.0)

        # Preemption classification
        self.assertEqual(
            classify_preemption((14.0, 19.9), [sp])["classification"],
            "verified_preemption",
        )
        concurrent_pkt = dict(queued=0.0, dispatch=10.0, stop=25.0, preemptions=0, spans=[(10.0, 25.0, False)])
        self.assertEqual(
            classify_preemption((14.0, 18.0), [concurrent_pkt])["classification"],
            "concurrent_engine",
        )
        ordered_pkt = dict(queued=0.0, dispatch=1.0, stop=8.0, preemptions=0, spans=[(1.0, 8.0, False)])
        self.assertEqual(
            classify_preemption((14.0, 18.0), [ordered_pkt])["classification"],
            "ordinary_queue_order",
        )
        self.assertEqual(classify_preemption((14.0, 18.0), [])["classification"], "inconclusive")

        # Stall attribution: separate >80ms display delay vs >80ms display gap & >40ms post-HexEn marker
        frames = [
            dict(notify_ms=0.0, submit_ms=2.0, enqueue_ms=2.0, first_dma_ms=10.0, marker_ms=11.0,
                 render_end_ms=13.0, display_ms=20.0, prior_hexen_end_ms=1.0, independent_marker_ms=11.0),
            dict(notify_ms=100.0, submit_ms=101.0, enqueue_ms=101.0, first_dma_ms=155.0, marker_ms=156.0,
                 render_end_ms=160.0, display_ms=190.0, prior_hexen_end_ms=102.0, independent_marker_ms=155.0),
        ]
        # Display timestamps at 20, 36, 52 ms (0 display gaps > 80ms!) even though frame 1 had >80ms notify->display delay
        attr = attribute_stalls(
            frames,
            rival_dma_spans=[(105.0, 154.0)],
            prior_hexen_spans=[],
            display_times_ms=[20.0, 36.0, 52.0],
        )
        self.assertEqual(attr["independent_marker_over_40ms_after_prior"], 1)
        self.assertEqual(attr["independent_marker_over_40ms_with_rival_work"], 1)
        self.assertEqual(attr["slow_display_delay_over_80ms"], 1)
        self.assertEqual(attr["long_display_gap_over_80ms"], 0)
        self.assertGreaterEqual(attr["timelines"]["p95"]["unknown_ms"], 0.0)

    def test_bridge_report_parity_canary_zero_copy_gates(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            study = {
                "schema": 1,
                "platform": {"cpu": "X2E", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120},
                "qairt_version": "2.53.0.0",
                "fastrpc_heap_id": 25,
                "tensor_layout": {"in_dims": [1, 224, 384, 32], "out_dims": [1, 224, 384, 4]},
                "allocator_version": "rpcmem_ion_v1_ext_host_memory",
                "modes": {
                    "raw": {"supported": True, "u16_diff_count": 0, "canary_intact": True, "wraparound_ok": True},
                    "vk_bidir": {
                        "direction": "gpu_to_htp_to_gpu",
                        "supported": True,
                        "same_backing_allocation": True,
                        "no_intermediate_copy": True,
                        "remaining_copies": 0,
                        "u16_diff_count": 0,
                        "canary_intact": True,
                        "wraparound_ok": True,
                    },
                    "corrupted_canary": {
                        "direction": "gpu_to_htp",
                        "supported": True,
                        "same_backing_allocation": True,
                        "no_intermediate_copy": True,
                        "u16_diff_count": 0,
                        "canary_intact": False,
                        "wraparound_ok": False,
                    },
                },
            }
            (folder / "bridge_study.json").write_text(json.dumps(study), encoding="utf-8")
            rep = bridge_report(folder)
            self.assertFalse(rep["installable"])
            self.assertTrue(rep["edges"]["vk_bidir"]["verified_zero_copy"])
            self.assertFalse(rep["edges"]["corrupted_canary"]["verified_zero_copy"])
            self.assertIn("canary_corrupted", rep["rejections"]["corrupted_canary"])

    def test_explicit_slot_ring_cpp_state_machine(self):
        from scripts.run_universal_overlay import COMPILER
        # On x64 Windows, use the toolset that owns the installed STL.
        # The runner's standalone LLVM can lag the VS headers by a release.
        env = os.environ.copy()
        cl = None
        if sys.platform == "win32" and platform.machine().lower() in ("amd64", "x86_64"):
            cl = shutil.which("cl.exe")
            finder = Path(env.get("ProgramFiles(x86)", "")) / "Microsoft Visual Studio/Installer/vswhere.exe"
            if not cl and finder.is_file():
                root = subprocess.check_output([
                    str(finder), "-latest", "-products", "*", "-requires",
                    "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property", "installationPath",
                    "-utf8"], encoding="utf-8", timeout=20).strip()
                if root:
                    env["HEXEN_VCVARS"] = str(Path(root) / "VC/Auxiliary/Build/vcvars64.bat")
                    output = subprocess.check_output(
                        'cmd.exe /d /u /c call "%HEXEN_VCVARS%" >nul && set',
                        env=env, timeout=60, encoding="utf-16-le")
                    for line in output.splitlines():
                        name, sep, value = line.partition("=")
                        if name and sep:
                            env[name.upper()] = value
                    cl = shutil.which("cl.exe", path=env.get("PATH"))
        if not cl and not COMPILER.is_file():
            self.skipTest("Compiler unavailable")
        cpp = r"""
#include <cassert>
#include "explicit_slot_ring.hpp"

int main() {
    using qnn_ion_shm::ExplicitSlotRing;
    using qnn_ion_shm::SlotState;
    ExplicitSlotRing<3> ring(1);

    // Hold all 3 slots in DisplayReading -> acquire_writable must refuse early reuse (-1)
    for (int i = 0; i < 3; ++i) {
        int s = ring.acquire_writable();
        assert(s == i);
        assert(ring.mark_gpu_complete(size_t(s), uint64_t(i + 1), ring.generation(), uint64_t(i + 1), false));
        int h = ring.claim_newest_for_htp();
        assert(h == s);
        assert(ring.complete_htp(size_t(h), ring.generation(), uint64_t(i + 1), false));
        assert(ring.begin_display_read(size_t(h), ring.generation()));
    }
    assert(ring.acquire_writable() == -1);
    ring.end_display_read(0);
    assert(ring.acquire_writable() == 0);

    // Timeout MUST move slot to TimedOut and block reuse until recover_timed_out
    assert(!ring.mark_gpu_complete(0, 99, ring.generation(), 99, true));
    assert(ring.slot(0).state == SlotState::TimedOut);
    ring.recover_timed_out(0);
    assert(ring.slot(0).state == SlotState::Free);

    // Generation bump / resize discards stale GPU & HTP completions cleanly
    int g = ring.acquire_writable();
    assert(g == 0);
    uint64_t old_gen = ring.generation();
    ring.bump_generation();
    assert(!ring.mark_gpu_complete(size_t(g), 200, old_gen, 200, false));
    assert(ring.slot(size_t(g)).state == SlotState::Free);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "ring_test.cpp"
            exe = Path(tmp) / "ring_test.exe"
            p.write_text(cpp, encoding="utf-8")
            cmd = ([cl, "/nologo", "/std:c++17", "/EHsc", "/MT", "/O2", "/I", str(ROOT / "native"),
                    str(p), "/Fe:" + str(exe)] if cl else
                   [str(COMPILER), "-std=c++17", "-O2", "-static", "-I" + str(ROOT / "native"), str(p), "-o", str(exe)])
            subprocess.run(cmd, cwd=tmp, env=env, check=True, timeout=60)
            subprocess.run([str(exe)], cwd=ROOT, check=True, timeout=20)

    def test_soc_scope_cache_routing_and_cli_report(self):
        created_keys = []
        try:
            with tempfile.TemporaryDirectory() as tmp:
                d = Path(tmp)
                (d / "capability_report.json").write_text(json.dumps({
                    "schema": 1,
                    "platform": {"cpu": "TestCPU", "os_build": 28000, "ac": 1, "saver": 0, "primary_hz": 120},
                    "dxgi_d3d12": {"adapter": {"name": "TestGPU", "luid": 1}},
                    "vulkan": [],
                }), encoding="utf-8")
                c_res = cache(d)
                created_keys.append(c_res["key"])
                self.assertEqual(c_res["kind"], "capability_report")
                self.assertFalse(c_res["installable"])

            res = subprocess.run(
                [sys.executable, "-B", "-m", "scripts.tune_pipeline", "--gpu-sched-lab", "report"],
                cwd=ROOT, capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            self.assertIn("GPU Scheduling", res.stdout)

            with tempfile.TemporaryDirectory() as ghome, tempfile.TemporaryDirectory() as rtmp:
                bad_path = Path(rtmp) / "bad.json"
                bad_path.write_text(json.dumps(_valid_live_report(synthetic_only=True)), encoding="utf-8")
                bad_res = subprocess.run(
                    [sys.executable, "-B", "-m", "scripts.tune_pipeline",
                     "--graphics-install", str(bad_path), "--graphics-home", ghome],
                    cwd=ROOT, capture_output=True, text=True, timeout=30,
                )
                self.assertNotEqual(bad_res.returncode, 0)

                good_v1 = Path(rtmp) / "v1.json"
                good_v2 = Path(rtmp) / "v2.json"
                good_v1.write_text(json.dumps(_valid_live_report(policy={"renderer": "DX12 Overlap", "tag": "cli1"})), encoding="utf-8")
                good_v2.write_text(json.dumps(_valid_live_report(policy={"renderer": "DX12 Overlap", "tag": "cli2"})), encoding="utf-8")
                for pth in (good_v1, good_v2):
                    ok = subprocess.run(
                        [sys.executable, "-B", "-m", "scripts.tune_pipeline",
                         "--graphics-install", str(pth), "--graphics-home", ghome],
                        cwd=ROOT, capture_output=True, text=True, timeout=30,
                    )
                    self.assertEqual(ok.returncode, 0, msg=ok.stderr)
                key = graphics_profile_key(_valid_scope())
                rb = subprocess.run(
                    [sys.executable, "-B", "-m", "scripts.tune_pipeline",
                     "--graphics-rollback", key, "--graphics-home", ghome],
                    cwd=ROOT, capture_output=True, text=True, timeout=30,
                )
                self.assertEqual(rb.returncode, 0, msg=rb.stderr)
        finally:
            for k in created_keys:
                (SOC_DIR / f"{k}.json").unlink(missing_ok=True)


if __name__ == "__main__":
    unittest.main()
