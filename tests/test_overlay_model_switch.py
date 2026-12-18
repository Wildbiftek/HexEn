"""Opt-in live Hexagon regression. Set HEXEN_TEST_SWITCH_BUNDLE to a unified 320 bundle."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
import unittest

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts import run_universal_overlay as overlay


@unittest.skipUnless(os.environ.get("HEXEN_TEST_SWITCH_BUNDLE"), "requires a local Hexagon test bundle")
class ModelSwitchTests(unittest.TestCase):
    def test_foreground_tray_owner(self):
        """Opt in on an unlocked desktop. Do not send commands to an unrelated player."""
        import ctypes as ct
        from ctypes import wintypes as wt

        class Icon(ct.Structure):
            _fields_ = [("size",wt.DWORD),("window",wt.HWND),("uid",wt.UINT),("guid",ct.c_byte*16)]

        user = ct.windll.user32
        user.FindWindowW.restype = wt.HWND
        cls = "HexEn.TrayWindow.v1"
        if user.FindWindowW(cls,None):
            self.skipTest("A tray instance is already running")
        exe = overlay.build_overlay()
        env = os.environ.copy()
        env.pop("ADSP_LIBRARY_PATH",None)
        flags = subprocess.CREATE_NO_WINDOW
        config = Path(os.environ["HEXEN_TEST_SWITCH_BUNDLE"]).resolve()
        cmd = [exe,"--config",config,"--monitor","0","--async","--threads","4",
               "--readback-depth","auto","--start-off","--hide-menu","--no-prefs"]
        with tempfile.TemporaryDirectory() as tmp:
            log = Path(tmp)/"player.log"
            with log.open("wb") as out:
                proc = subprocess.Popen(cmd, cwd=overlay.ROOT, env=env, creationflags=flags,
                                        stdout=out, stderr=subprocess.STDOUT)
            def owner():
                hwnd = user.FindWindowW(cls,None)
                pid = wt.DWORD()
                if hwnd:
                    user.GetWindowThreadProcessId(wt.HWND(hwnd),ct.byref(pid))
                return hwnd if pid.value==proc.pid else None

            try:
                until = time.monotonic()+30
                while time.monotonic()<until and proc.poll() is None:
                    if owner() and b"[overlay] Hexagon V" in log.read_bytes():
                        break
                    time.sleep(.1)
                hwnd = owner()
                self.assertTrue(hwnd)
                self.assertRegex(log.read_text(errors="replace"),r"\[overlay\] Hexagon V\d+ ready:")
                icon = Icon(ct.sizeof(Icon),hwnd,1)
                rect = wt.RECT()
                self.assertEqual(ct.windll.shell32.Shell_NotifyIconGetRect(ct.byref(icon),ct.byref(rect)),0)
                second = subprocess.run(cmd+["--tray"],cwd=overlay.ROOT,env=env,creationflags=flags,
                                        capture_output=True,timeout=10,check=True)
                self.assertIn(b"[tray] existing instance requested",second.stderr)
                self.assertEqual(owner(),hwnd)
            finally:
                if proc.poll() is None:
                    hwnd=owner()
                    if hwnd:
                        user.PostMessageW(wt.HWND(hwnd),0x10,0,0)
                    try:
                        proc.wait(timeout=12)
                    except subprocess.TimeoutExpired:
                        proc.terminate()
                        proc.wait(timeout=5)
            self.assertEqual(proc.returncode,0)

    def test_native_tray_without_preconfigured_dsp_path(self):
        sdk, _ = resolve_runtime_sdk()
        env = sdk_htp_environment(sdk)
        env.pop("ADSP_LIBRARY_PATH", None)
        exe = overlay.build_overlay()
        with tempfile.TemporaryDirectory() as other:
            result = subprocess.run([exe, "--check-tray"], cwd=other, env=env,
                                    capture_output=True, check=True, timeout=90)
        info = json.loads(result.stdout)
        self.assertTrue(info["ready"])
        self.assertGreater(info["presets"], 0)

    def test_async_history_uses_only_completed_edits_and_rejects_cuts(self):
        source = Path(os.environ["HEXEN_TEST_SWITCH_BUNDLE"]).resolve()
        sdk, _ = resolve_runtime_sdk()
        exe = overlay.build_overlay()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for i, value in enumerate((20,220)):
                (root/f"{i}.bgra").write_bytes(bytes([value, 90, value, 255]) * (2880*1800))
            frames = [dict(in_bgra=str(root/f"{i//2}.bgra"), out_bgra=str(root/f"out{i}.bgra"))
                      for i in range(4)]
            spec, report = root/"jobs.json", root/"report.json"
            job = dict(name="cut", preset="1x_320", frames=frames, temporal=.3,
                       temporal_reprojection=True, reset_temporal_per_frame=False,
                       source_fps=60, async_cadence_fps=30, npu_latency_ms=14)
            local = dict(job, name="local_only", temporal_reprojection=False, local_motion=True,
                         frames=[dict(f, out_bgra=str(root/f"local{i}.bgra")) for i,f in enumerate(frames)])
            spec.write_text(json.dumps(dict(jobs=[job, local], report_json=str(report))))
            subprocess.run([exe, "--config", source, "--render-batch", spec],
                           env=sdk_htp_environment(sdk), timeout=120, check=True, capture_output=True)
            baseline, motion = json.loads(report.read_bytes())["jobs"]
            self.assertTrue(motion["local_motion"])
            self.assertFalse(motion["temporal_reprojection"])
            self.assertFalse(baseline["local_motion"])
            rows = baseline["frames"]
            self.assertEqual([r["edit_src_idx"] for r in rows], [-1,0,0,2])
            self.assertEqual([r["age_frames"] for r in rows], [None,1,None,1])
            self.assertEqual([r["suppressed_edit"] for r in rows], [False,False,True,False])
            self.assertEqual(sum(r["npu_calls"] for r in rows), 2)
            for i in (0,2):
                self.assertTrue((root/f"out{i}.bgra").read_bytes() == (root/f"{i//2}.bgra").read_bytes())
            for expected, actual in zip(rows, motion["frames"], strict=True):
                self.assertEqual(actual["local_blocks"], 0)
                for key in ("edit_src_idx", "suppressed_edit", "age_frames", "npu_calls", "out_fnv64"):
                    self.assertEqual(expected[key], actual[key], key)

    def test_repeated_corrections_allow_idle_and_restore(self):
        source = Path(os.environ["HEXEN_TEST_SWITCH_BUNDLE"]).resolve()
        manifest = json.loads((source / "unified_manifest.json").read_bytes())
        if "2x_320" not in {p["id"] for p in manifest["presets"]}:
            self.skipTest("requires a two-pass 320 model")
        sdk, _ = resolve_runtime_sdk()
        exe = overlay.build_overlay()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # A, A, B followed by exact alternation. Only a third novel scene
            # can require a new graph after the NPU enters idle.
            for i in (1, 2, 3):
                (root/f"{i}.bgra").write_bytes(bytes([40*i, 64, 80, 255]) * (2880*1800))
            paths = [str(root/f"{i}.bgra") for i in [1, 1, 2] + [1, 2]*6 + [3]]
            listing = root/"idle.txt"
            listing.write_text("\n".join(paths), encoding="utf-8")
            for mode in ("--sync", "--async"):
                report = root/f"{mode}.json"
                subprocess.run([exe, "--config", source, "--threads", "8", "--preset", "2x_320",
                                mode, "--bench-sustained-replay", listing, "--session-seconds", "2",
                                "--session-log", report, "--no-synth-pan", "--replay-hz", "15"],
                               cwd=overlay.ROOT, env=sdk_htp_environment(sdk), timeout=90, check=True)
                result = json.loads(report.read_bytes())
                power = result["power_audit"]
                self.assertGreater(result["counters"]["returned_corrections"], 4)
                self.assertGreaterEqual(power["relax_transitions"], 1)
                self.assertGreaterEqual(power["restore_transitions"], 1)
                for key in ("last_relax_rpc_rc", "last_relax_dcvs_rc", "last_restore_rpc_rc", "last_restore_dcvs_rc"):
                    self.assertEqual(power[key], 0, key)

    def test_all_grid_input_codes(self):
        source = Path(os.environ["HEXEN_TEST_SWITCH_BUNDLE"]).resolve()
        manifest = json.loads((source/"unified_manifest.json").read_bytes())
        sdk, _ = resolve_runtime_sdk(bundle_dir=source)
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp)/"lift.json"
            subprocess.run([overlay.build_overlay(),"--config",source,"--threads","8",
                            "--verify-energy-candidates","lift_equiv",report],
                           cwd=overlay.ROOT, env=sdk_htp_environment(sdk), check=True, timeout=90)
            data = json.loads(report.read_bytes())
            self.assertEqual(data["frames"],8)
            self.assertEqual([row["graph"] for row in data["grids"]], [g["name"] for g in manifest["graphs"]])
            self.assertTrue(all(row["codes"]>0 and not row["different"] for row in data["grids"]))
            self.assertTrue(data["all_checks_passed"])

    def test_exact_partial_reuse(self):
        source = Path(os.environ["HEXEN_TEST_SWITCH_BUNDLE"]).resolve()
        manifest = json.loads((source / "unified_manifest.json").read_bytes())
        if "2x_320_384" not in {p["id"] for p in manifest["presets"]}:
            self.skipTest("requires the mixed 320 to 384 preset")
        sdk, _ = resolve_runtime_sdk()
        exe = overlay.build_overlay()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            frame = bytearray([110, 110, 110, 255]) * (2880*1800)
            paths = []
            # Each of these points affects one of the two proxy grids.
            for i in range(4):
                if i == 1:
                    frame[(6*2880+6)*4+2] = 250
                if i == 2:
                    frame[(7*2880+7)*4] = 250
                if i == 3:
                    for y in range(800, 900):
                        offset = (y*2880 + 1500)*4
                        frame[offset:offset+800] = bytes([255])*800
                path = root / f"input{i}.bgra"
                path.write_bytes(frame)
                paths.append(str(path))
            inputs, report = root / "frames.txt", root / "result.json"
            inputs.write_text("\n".join(paths), encoding="utf-8")
            subprocess.run([exe, "--config", source, "--threads", "8", "--preset", "2x_320_384",
                            "--bench-frames-list", inputs, "--verify-energy-candidates", "repeat_equiv", report],
                           cwd=overlay.ROOT, env=sdk_htp_environment(sdk), stdout=subprocess.DEVNULL,
                           check=True, timeout=120)
            result = json.loads(report.read_bytes())
            for mode in ("sync", "async"):
                row = result[mode]
                self.assertTrue(row["byte_identical"])
                self.assertEqual(row["baseline_calls"], 16)
                self.assertEqual(row["executed_calls"], 9)
                self.assertEqual(row["reused_first_only"], 1)
                self.assertEqual(row["reused_calls"], 7)

            # The returning scene and the resident scene differ on just one
            # grid. Neither a shared coarse grid nor a stale key may win.
            report.unlink()
            subprocess.run([exe, "--config", source, "--threads", "8", "--preset", "2x_320_384",
                            "--bench-frames-list", inputs, "--verify-energy-candidates", "return_equiv", report],
                           cwd=overlay.ROOT, env=sdk_htp_environment(sdk), stdout=subprocess.DEVNULL,
                           check=True, timeout=120)
            result = json.loads(report.read_bytes())
            self.assertTrue(result["all_checks_passed"])
            self.assertEqual(result["sync"]["returned_corrections"], 3)
            self.assertEqual(result["async"]["returned_corrections"], 3)
            for mode in ("sync", "async"):
                row = result[mode]
                self.assertTrue(row["byte_identical"])
                self.assertEqual(row["executed_calls"] + row["reused_calls"], 24)

    def test_switch_and_double_failure(self):
        source = Path(os.environ["HEXEN_TEST_SWITCH_BUNDLE"]).resolve()
        manifest = json.loads((source / "unified_manifest.json").read_bytes())
        self.assertIn("1x_320", [p["id"] for p in manifest["presets"]])
        sdk, _ = resolve_runtime_sdk(bundle_dir=source)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            exe = root / "switch_test.exe"
            cmd = overlay.overlay_compile_command(overlay.COMPILER, overlay.ROOT / "tests/overlay_model_switch.cpp", exe)
            subprocess.run(cmd, cwd=overlay.ROOT, check=True, timeout=180)
            # A session hint, cwd, bundle ancestor and PATH must never redirect QNN.
            decoy = root / "qairt" / "99" / "lib" / "aarch64-windows-msvc"
            decoy.mkdir(parents=True)
            for name in ("QnnHtp.dll", "QnnSystem.dll", "libcdsprpc.dll"):
                (decoy / name).write_bytes(b"not a library")
                (root / name).write_bytes(b"not a library")
            (root / "metadata").mkdir()
            (root / "metadata/unified_manifest.json").write_text("{", encoding="utf-8")
            for name in ("good", "other", "weights", "rollback"):
                dest = root / name
                (dest / "context").mkdir(parents=True)
                for rel in ("unified_manifest.json", "context/context.bin"):
                    shutil.copyfile(source / rel, dest / rel)
                if name != "rollback":
                    session = json.loads((source / "session.json").read_bytes())
                    session["sdk"] = str(decoy)
                    (dest / "session.json").write_text(json.dumps(session), encoding="utf-8")
                if name != "weights":
                    for graph in manifest["graphs"]:
                        file = graph["weights_file"]
                        self.assertEqual(Path(file).name, file)
                        shutil.copyfile(source / file, dest / file)
            env = sdk_htp_environment(sdk)
            env["PATH"] = str(decoy) + os.pathsep + env["PATH"]
            subprocess.run([exe, root], cwd=root, env=env,
                           check=True, timeout=150)
