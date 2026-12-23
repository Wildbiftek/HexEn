"""Unit tests for locked pacing infrastructure, autotuner --thermal-cadence, EDID/VRR parsing, A1/A2/A3/B1/B3."""
from __future__ import annotations

import csv
from dataclasses import asdict
import json
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

from scripts import (
    analyze_governor_replay,
    analyze_pace_gaps,
    b1_power_soak,
    b3_phase_binning,
    locked_lab_helpers,
    tune_pipeline as pipeline,
)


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


def _make_edid(min_hz: int = 30, max_hz: int = 120, adaptive_sync: bool = True) -> bytes:
    buf = bytearray(256 if adaptive_sync else 128)
    buf[0:8] = b"\x00\xff\xff\xff\xff\xff\xff\x00"
    # Mfg "SDC"
    buf[8:10] = struct.pack(">H", ((ord("S") - 64) << 10) | ((ord("D") - 64) << 5) | (ord("C") - 64))
    struct.pack_into("<H", buf, 10, 0x422C)
    # Range limits descriptor at offset 54 (0xFD)
    buf[54:58] = b"\x00\x00\x00\xfd"
    buf[58] = 0x00
    buf[59] = min_hz
    buf[60] = max_hz
    buf[61] = 230
    buf[62] = 230
    buf[63] = 71
    buf[64] = 0x01
    # Monitor name descriptor at offset 72 (0xFC)
    buf[72:77] = b"\x00\x00\x00\xfc\x00"
    buf[77:90] = b"ATNA60HR07-0\n"
    buf[126] = 1 if adaptive_sync else 0
    if adaptive_sync:
        ext = memoryview(buf)[128:256]
        ext[0] = 0x70  # DisplayID
        ext[1] = 0x20
        ext[2] = 15    # payload bytes
        # Block tag 0x2B, rev 0, len 12
        ext[5] = 0x2B
        ext[6] = 0
        ext[7] = 12
        ext[8:20] = bytes.fromhex("27001e77000027001e3b0000")
    return bytes(buf)


class LockedPacingAndAutotunerTests(unittest.TestCase):
    def test_edid_vrr_and_fixed_decoding(self) -> None:
        vrr = locked_lab_helpers._decode_edid(_make_edid(30, 120, True))
        self.assertTrue(vrr["valid_header"])
        self.assertEqual(vrr["manufacturer"], "SDC")
        self.assertEqual(vrr["display_name"], "ATNA60HR07-0")
        self.assertEqual(vrr["range_limits"]["min_vfreq_hz"], 30)
        self.assertEqual(vrr["range_limits"]["max_vfreq_hz"], 120)
        self.assertTrue(vrr["range_limits"]["continuous_frequency"])
        self.assertEqual(len(vrr["displayid_adaptive_sync"]), 1)
        self.assertEqual(vrr["displayid_adaptive_sync"][0]["tag"], "0x2B")

        fixed = locked_lab_helpers._decode_edid(_make_edid(60, 60, False))
        self.assertFalse(fixed["displayid_adaptive_sync"])
        self.assertEqual(fixed["range_limits"]["min_vfreq_hz"], 60)

    def test_a1_telescoping_gap_attribution_and_energy_fallback(self) -> None:
        # Build synthetic 32-frame 120 Hz timeline (nominal 41.6667 ms == 5 refreshes)
        T = 1000.0 / 120.0
        records = []
        t_cb = 1000.0
        for i in range(32):
            cb = t_cb
            # Normal: cap->pres=0.5, render=25.0, vblank_slack=8.0 -> disp = cb + 33.5
            extra_cb = 0.0
            extra_slot = 0.0
            extra_gpu = 0.0
            extra_vblank = 0.0
            if i == 10:
                extra_gpu = 42.0   # waiting_behind_game_gpu
            elif i == 15:
                extra_cb = 41.667  # no_new_game_frame
            elif i == 20:
                extra_slot = 25.0  # late_capture_or_no_slot
            elif i == 25:
                extra_vblank = 3 * T  # missed_refresh_quantization (> 1.5x med_gap)
            t_cb += 5 * T + extra_cb
            cb = t_cb
            cap_to_pres = 0.5 + extra_slot
            render = 25.0 + extra_gpu
            vblank = 8.0 + extra_vblank
            pres = cb + cap_to_pres
            ready = pres + render
            disp = ready + vblank
            records.append({
                "idx": i,
                "present_mode": "8",
                "callback_ms": cb,
                "drain_begin_ms": cb + 0.1,
                "drain_end_ms": cb + 0.2,
                "present_at_ms": pres,
                "until_displayed_ms": render + vblank,
                "render_present_ms": render,
                "ready_ms": ready,
                "disp_ms": disp,
                "cap_to_drain_ms": 0.1,
                "cap_to_present_ms": cap_to_pres,
                "cap_to_ready_ms": cap_to_pres + render,
                "accepted_effect": True,
                "eff_cap_wait_ms": 0.0,
            })

        a1 = analyze_pace_gaps.analyze_arm_a1(records)
        self.assertEqual(a1["causes"].get("waiting_behind_game_gpu"), 1)
        self.assertEqual(a1["causes"].get("no_new_game_frame"), 1)
        self.assertEqual(a1["causes"].get("late_capture_or_no_slot"), 1)
        self.assertEqual(a1["causes"].get("missed_refresh_quantization"), 1)
        self.assertEqual(a1["causes"].get("unknown", 0), 0)

        # Verify energy loader uses window_power when rails == {} (off/blit)
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "0-off.energy.json").write_text(json.dumps({
                "fresh_corrections": 0,
                "rails": {},
                "window_power": {
                    "GPU": {"mean_w": 18.0},
                    "SOC": {"mean_w": 41.5},
                    "NPU": {"mean_w": 0.07},
                    "CPU_CLUSTER_0": {"mean_w": 2.0},
                    "CPU_CLUSTER_1": {"mean_w": 8.0},
                    "CPU_CLUSTER_2": {"mean_w": 9.0},
                },
            }), encoding="utf-8")
            rows = analyze_pace_gaps.collect_energy_comparison(d)
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0]["GPU_w"], 18.0)
            self.assertEqual(rows[0]["SOC_w"], 41.5)
            self.assertEqual(rows[0]["CPU_w"], 19.0)

    def test_a2_simulation_reproduction_and_delay_gate(self) -> None:
        T = 1000.0 / 120.0
        records = []
        # Bimodal GPU spikes (35 ms vs 85 ms) matching real Clair Obscur behavior -> P90 adds > 8.3 ms
        for i in range(60):
            cb = 1000.0 + i * 5 * T
            render = 82.0 if (i % 5 == 0) else 34.0
            ready = cb + 0.5 + render
            k = int(-(-((ready - 1000.0) / T) // 1))
            disp = 1000.0 + max(1, k) * T
            records.append({
                "idx": i,
                "present_mode": "8",
                "callback_ms": cb,
                "drain_begin_ms": cb + 0.1,
                "drain_end_ms": cb + 0.2,
                "present_at_ms": cb + 0.5,
                "until_displayed_ms": disp - (cb + 0.5),
                "render_present_ms": render,
                "ready_ms": ready,
                "disp_ms": disp,
                "cap_to_drain_ms": 0.1,
                "cap_to_present_ms": 0.5,
                "cap_to_ready_ms": 0.5 + render,
                "accepted_effect": True,
                "eff_cap_wait_ms": 0.0,
            })
        a2 = analyze_pace_gaps.simulate_arm_a2(records)
        self.assertTrue(a2["reproduced_within_10pct"])
        p90 = a2["simulations"]["rolling_p90"]
        self.assertGreater(p90["added_delay_ms"]["p50"], 8.3)

    def test_a3_governor_replay_dwell_and_hysteresis(self) -> None:
        # 2s cadence: 35W (Cool) -> 40W (Warm immediately) -> 49W x2 (>=3s dwell -> Hot) -> 44W (stays Hot) -> 41W x2 (back to Warm)
        samples = [
            (1000.0, 35.0, 1, 1.0),
            (4500.0, 40.0, 1, 1.0),
            (7000.0, 49.0, 1, 1.0),
            (9500.0, 49.0, 1, 1.0),
            (12000.0, 44.0, 1, 1.0),
            (14500.0, 41.0, 1, 1.0),
            (17000.0, 41.0, 1, 1.0),
        ]
        res = analyze_governor_replay.replay_series(samples)
        self.assertGreater(res["pct_warm"], 0.0)
        self.assertGreater(res["pct_hot"], 0.0)
        self.assertEqual(res["transitions"], 3)  # Cool->Warm->Hot->Warm

    def test_autotuner_thermal_cadence_candidates_measure_and_install_guard(self) -> None:
        base_arm = pipeline.Arm("2x_320_384", "async", motion=True)
        self.assertFalse(base_arm.thermal_cadence)
        self.assertEqual(base_arm.label(), "2x_320_384-async-off-local-8t")
        cad_arm = pipeline.Arm("2x_320_384", "async", motion=True, thermal_cadence=True)
        self.assertEqual(cad_arm.label(), "2x_320_384-async-off-local-cadence-8t")

        manifest = _sample_manifest()
        args = pipeline.parser().parse_args(["--presets", "2x_320_384", "--mode", "both", "--strategies", "off", "--thermal-cadence", "both"])
        arms = list(pipeline.candidates(manifest, args))
        async_arms = [a for a in arms if a.mode == "async"]
        sync_arms = [a for a in arms if a.mode == "sync"]
        self.assertEqual({a.thermal_cadence for a in async_arms}, {False, True})
        self.assertEqual({a.thermal_cadence for a in sync_arms}, {False})

        # _pick_stock_baseline isolates thermal_cadence cohorts
        def mk_row(pair: str, cad: bool, mj: float) -> dict:
            return {"arm": asdict(pipeline.Arm("2x_320_384", "async", pair=pair, motion=True, thermal_cadence=cad)),
                    "error": 1.0, "age": 35.0, "mj": mj, "score": 1.0}

        off_false = mk_row("off", False, 200.0)
        off_true = mk_row("off", True, 180.0)
        bal_true = mk_row("balanced", True, 179.0)
        self.assertIs(pipeline._pick_stock_baseline(bal_true, [off_false, off_true, bal_true]), off_true)

        # measure() forwards --thermal-cadence and validates top-level thermal_cadence
        with tempfile.TemporaryDirectory() as tmp:
            tdir = Path(tmp)
            listing = tdir / "frames.txt"
            ref = tdir / "reference.bgra"
            listing.write_text("", encoding="utf-8")
            ref.write_bytes(b"")
            seen_cmds: list[list[str]] = []

            def fake_launch(cmd, *, emit_cad: bool):
                seen_cmds.append(list(cmd))
                (tdir / "session.json").write_text(json.dumps({
                    "pipeline_key": "k1",
                    "thermal_cadence": emit_cad,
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
                res = pipeline.measure(cad_arm, m_args, listing, ref, lambda c: fake_launch(c, emit_cad=True), _Sampler())
                self.assertIn("--thermal-cadence", seen_cmds[-1])
                self.assertTrue(res["arm"]["thermal_cadence"])
                with self.assertRaisesRegex(ValueError, "differed from request"):
                    pipeline.measure(cad_arm, m_args, listing, ref, lambda c: fake_launch(c, emit_cad=False), _Sampler())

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
            with self.assertRaisesRegex(ValueError, "Thermal-cadence"):
                pipeline.install(dict(key="100", ac=1, settings={**base_settings, "thermal_cadence": "on"}, rows=[normal_row]), tdir)
            with self.assertRaisesRegex(ValueError, "Thermal-cadence"):
                pipeline.install(dict(key="100", ac=1, settings=base_settings, rows=[{**normal_row, "arm": asdict(cad_arm)}]), tdir)

            pipeline.install(dict(key="100", ac=1, settings=base_settings, rows=[normal_row]), tdir)
            installed = json.loads((tdir / "100.json").read_text(encoding="utf-8"))
            self.assertNotIn("thermal_cadence", installed["rows"][0])

    def test_b1_parser_and_b3_quarter_binning(self) -> None:
        pj = b1_power_soak.parse_producer_stdout("READY 123 1000 10000000\n{\"batches_per_s\": 58.2}\n")
        self.assertEqual(pj["batches_per_s"], 58.2)

        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            p_csv = d / "prod.csv"
            c_csv = d / "cons.csv"
            # qpc_hz = 10MHz, gpu_hz = 1MHz -> 10 CPU ticks per GPU tick; 1 batch = 20 ms at [1000..1020] ms
            with p_csv.open("w", newline="", encoding="utf-8") as f:
                w = csv.writer(f)
                w.writerow(["seq", "submit_qpc", "submit_after_qpc", "fence_wake_qpc", "gpu_start_ts", "gpu_end_ts", "gpu_batch_ms", "cal_dev", "cal_qpc", "chunks", "units"])
                w.writerow([1, 10000000, 10000100, 10200000, 1000000, 1020000, 20.0, 1000000, 10000000, 4, 32])
            with c_csv.open("w", newline="", encoding="utf-8") as f:
                w = csv.writer(f)
                w.writerow(["seq", "submit_qpc", "submit_after_qpc", "gpu_start_qpc", "gpu_end_qpc", "fence_wake_qpc", "gpu_ts0", "gpu_ts1", "cal_dev", "cal_qpc", "cal_max_dev_ns", "submit_overhead_ms", "observed_service_delay_ms", "gpu_exec_ms", "cpu_fence_wait_ms", "timed_out"])
                # Submit at 1002 ms (q0_25 -> 16ms), 1018 ms (q75_100 -> 4ms)
                w.writerow([1, 10020000, 10020100, 0, 0, 0, 0, 0, 0, 0, 0, 0.01, 16.0, 0.5, 16.0, 0])
                w.writerow([2, 10180000, 10180100, 0, 0, 0, 0, 0, 0, 0, 0, 0.01, 4.0, 0.5, 4.0, 0])
            res = b3_phase_binning.analyze_round(p_csv, c_csv, {"hz": 10000000, "gpu_timestamp_hz": 1000000}, {})
            self.assertEqual(res["matched_in_batch"], 2)
            self.assertEqual(res["best_quarter"], "q75_100")
            self.assertEqual(res["quarters"]["q0_25"]["p95"], 16.0)
            self.assertEqual(res["quarters"]["q75_100"]["p95"], 4.0)


if __name__ == "__main__":
    unittest.main()
