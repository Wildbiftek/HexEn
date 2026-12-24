import unittest
from unittest.mock import patch

from scripts import run_universal_overlay as launcher


class StandaloneLauncher(unittest.TestCase):
    def launch(self,*args):
        with patch("sys.argv",["HexEn","--frame-gen-only",*args]), \
             patch.object(launcher,"resolve_default_bundle",side_effect=AssertionError("model lookup")), \
             patch.object(launcher,"build_overlay",return_value="player.exe"), \
             patch.object(launcher.subprocess,"call",return_value=0) as run:
            self.assertEqual(launcher.main(),0)
            return run.call_args.args[0]

    def test_no_bundle_or_implicit_sync(self):
        self.assertEqual(self.launch(),["player.exe","--frame-gen-only","--monitor","0"])
        self.assertEqual(self.launch("--title","my example","--start-off","--hdr","off"),
                         ["player.exe","--frame-gen-only","--start-off","--title-match","my example","--hdr","off"])
        self.assertEqual(self.launch("--active")[-1],"--active")
        self.assertEqual(self.launch("--hwnd","123")[-2:],["--hwnd","123"])

    def test_optional_motion_only(self):
        from pathlib import Path
        cmd=self.launch("--htp-motion","local-motion")
        self.assertEqual(cmd[2:4],["--htp-motion",str(Path("local-motion").resolve())])
        self.assertNotIn("--config",cmd)

    def test_framewarp_mode_flags(self):
        self.assertEqual(self.launch("--frame-gen-mode", "warp"),
                         ["player.exe", "--frame-gen-only", "--frame-gen-mode", "warp", "--monitor", "0"])
        self.assertEqual(self.launch("--frame-gen-mode", "interpolate"),
                         ["player.exe", "--frame-gen-only", "--monitor", "0"])
        with patch("sys.argv", ["HexEn", "--frame-gen-warp", "--title", "demo"]), \
             patch.object(launcher, "resolve_default_bundle", side_effect=AssertionError("model lookup")), \
             patch.object(launcher, "build_overlay", return_value="player.exe"), \
             patch.object(launcher.subprocess, "call", return_value=0) as run:
            self.assertEqual(launcher.main(), 0)
            self.assertEqual(run.call_args.args[0],
                             ["player.exe", "--frame-gen-only", "--frame-gen-mode", "warp", "--title-match", "demo"])
        for flags in (("--frame-gen-mode", "warp", "--htp-motion", "local-motion"),):
            with patch("sys.stderr"), self.assertRaises(SystemExit) as caught:
                self.launch(*flags)
            self.assertEqual(caught.exception.code, 2)
        with patch("sys.argv", ["HexEn", "--frame-gen-mode", "warp"]), patch("sys.stderr"), \
             self.assertRaises(SystemExit) as caught:
            launcher.main()
        self.assertEqual(caught.exception.code, 2)

    def test_no_unintended_monitor(self):
        for flags in (("--hwnd","0"),("--title",""),("--active","--monitor","0"),("--pid","99"),
                      ("--sync-frame-gen",),("--capture","dxgi"),("--monitor","-1")):
            with self.subTest(flags=flags), patch("sys.stderr"), self.assertRaises(SystemExit) as caught:
                self.launch(*flags)
            self.assertEqual(caught.exception.code,2)
