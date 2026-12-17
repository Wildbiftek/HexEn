"""Opt in with HEXEN_TEST_DX11_BUNDLE on the interactive Windows desktop."""
import ctypes
import itertools
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from nrprobe.dependency_check import resolve_runtime_sdk, sdk_htp_environment
from scripts import run_universal_overlay as overlay


@unittest.skipUnless(os.environ.get("HEXEN_TEST_DX11_BUNDLE"), "requires an interactive DX11 test desktop")
class Dx11Capture(unittest.TestCase):
    def test_legacy_and_flip(self):
        bundle = Path(os.environ["HEXEN_TEST_DX11_BUNDLE"]).resolve()
        env = sdk_htp_environment(resolve_runtime_sdk(bundle_dir=bundle)[0])
        app = overlay.build_overlay()
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / "target.exe"
            subprocess.run([overlay.COMPILER, "-std=c++17", "-static", "-municode", "-D_WIN32_WINNT=0x0A00",
                            "tests/dx11_capture.cpp", "-o", target, "-ld3d11", "-ldxgi", "-luser32"],
                           cwd=overlay.ROOT, check=True, timeout=90)
            cases = (("--sync", None), ("--async", None), ("--async", "system"), ("--sync", "1"))
            matrix = list(itertools.product(("discard", "flip"), cases))
            matrix.extend([("flip", ("--async", "adaptive")), ("pacing", ("--async", "eco"))])
            for mode, (schedule, policy) in matrix:
                with self.subTest(mode=mode, schedule=schedule, policy=policy), subprocess.Popen(
                    [target, mode], stdout=subprocess.PIPE, text=True
                ) as game:
                    hwnd = int(game.stdout.readline())
                    try:
                        log = Path(tmp) / f"{mode}.json"
                        subprocess.run([app, "--config", bundle, "--hwnd", str(hwnd), "--always-visible",
                                        "--no-prefs", "--hide-menu", schedule, "--preset", "1x_384",
                                        *(["--wgc-interval", policy] if policy else []),
                                        "--capture", "auto", "--session-seconds", "11" if mode == "pacing" else "3", "--session-log", log],
                                       cwd=overlay.ROOT, env=env, check=True, timeout=60, capture_output=True)
                        data = json.loads(log.read_bytes())
                        route = data["capture"]
                        frames = data["overall"]["overlay_presents_ok"]
                        stages = data["live_stages_ms"]
                        before, after = stages["interval_before"], stages["interval_after"]
                        print(mode, schedule, policy or "default", route["actual"], before, after,
                              frames, "presents", flush=True)
                        self.assertEqual(data["config"]["sync_mode"], schedule == "--sync")
                        self.assertEqual(data["wgc_interval_policy"], {None: 1, "system": 0, "1": 2,
                                                                        "adaptive": 3, "eco": 4}[policy])
                        if policy in ("adaptive", "eco"):
                            pacing = stages["pacing"]
                            print("Pacing", pacing, flush=True)
                            rejects = stages["rejections"]
                            self.assertEqual(sum(rejects[k] for k in ("grid", "invalid", "mismatch")),
                                             data["overall"]["suppressed_edits"])
                            if pacing["limited"]:
                                self.assertGreater(pacing["changes"], 0)
                            if pacing["changes"] and not pacing["failures"] and route["retries"] == 0:
                                self.assertEqual(after, 160000 if pacing["changes"] % 2 else 10000)
                        self.assertGreater(stages["samples"], 0)
                        self.assertGreater(stages["map"]["n"], 0)
                        if schedule == "--async":
                            self.assertGreater(stages["publication_to_present"]["n"], 0)
                            tail = stages["oldest_5pct_mean"]
                            self.assertEqual(tail["samples"], stages["input_age"]["n"])
                            self.assertEqual(tail["tail"], (tail["samples"]+19)//20)
                            parts = [tail[k] for k in ("prepare","pending","producer","ready","display_and_reuse")]
                            self.assertTrue(all(x >= 0 for x in parts))
                            self.assertAlmostEqual(sum(parts), tail["age"], places=4)
                        if route["actual"] == "Window WGC":
                            self.assertEqual(route["wgc_window_ticks"], after)
                        # Windows can decline a shorter interval. On older hosts both values are -1.
                        if route["actual"] != "Window WGC" or policy == "system" or (
                                policy is None and schedule == "--sync"):
                            self.assertEqual(before, after)
                        self.assertEqual(data["resolution"], [960, 540])
                        self.assertIn(route["actual"], ("Window WGC", "Monitor WGC crop"))
                        self.assertIsNotNone(route["first_frame_ms"])
                        self.assertGreater(frames, 5)
                        self.assertGreater(data["counters"]["npu_calls"], 5)
                    finally:
                        if game.poll() is None:
                            ctypes.windll.user32.PostMessageW(ctypes.c_void_p(hwnd), 0x0010, 0, 0)
                        self.assertEqual(game.wait(timeout=35), 0)
