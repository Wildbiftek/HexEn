"""Clean installation import, cancellation and local bundle protection."""
from io import BytesIO
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from PIL import Image

from scripts import onboard_dlss5 as onboard
from scripts import run_universal_overlay as overlay


class NativeImageInstall(unittest.TestCase):
    def test_locked_image_and_rollback(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            target, image = root/"HexEn.exe", root/"new.exe"
            target.write_bytes(b"old")
            image.write_bytes(b"new")
            with patch.object(overlay, "ROOT", root), patch.object(overlay, "OUT_DIR", root/"build"), \
                 patch.object(overlay.os, "replace", side_effect=[PermissionError(), OSError()]):
                if overlay.os.name != "nt":
                    self.skipTest("Windows executable replacement")
                with self.assertRaises(OSError):
                    overlay.publish_executable(image, target)
                self.assertEqual(target.read_bytes(), b"old")
                self.assertEqual(image.read_bytes(), b"new")
            overlay.publish_executable(image, target)
            self.assertEqual(target.read_bytes(), b"new")


class TrayOnboarding(unittest.TestCase):
    def setUp(self):
        tmp=tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root=Path(tmp.name)
        self.source=self.root/"sample.zip"
        self.source.write_bytes(b"fixture")
        self.model=self.root/"models"/"dlss5_presetb_unified"
        for item in (patch.object(onboard,"ROOT",self.root),
                     patch.object(onboard,"inspect_weights_source",return_value=["preset-b"])):
            item.start()
            self.addCleanup(item.stop)
        self.args=["--tray-import","--skip-dep-check","--weights",str(self.source)]

    def test_pending_picker_does_not_require_a_model(self):
        with patch.object(overlay,"resolve_default_bundle",return_value=self.model), \
             patch.object(overlay,"build_overlay",return_value=self.root/"bin"/"test.exe"), \
             patch.object(overlay,"_start_tray",return_value=0) as start:
            with patch("sys.argv",["overlay","--tray"]):
                self.assertEqual(overlay.main(),0)
            self.assertEqual(start.call_args.args[0], [str(self.root/"bin"/"test.exe"),"--tray"])

    def test_canceled_picker_has_distinct_exit_code(self):
        with patch.object(onboard,"pick_weights_file_windows",return_value=None), \
             patch.object(onboard.subprocess,"run") as run:
            self.assertEqual(onboard.main(["--tray-import","--skip-dep-check"]),3)
            run.assert_not_called()

    def test_incomplete_conversion_never_becomes_an_install(self):
        with patch.object(onboard.subprocess,"run") as convert:
            self.assertEqual(onboard.main(self.args),1)
            convert.assert_called_once()
            self.assertFalse(self.model.exists())

    def test_install_then_preserve_existing_weights(self):
        def build(cmd,**kwargs):
            dest=Path(cmd[cmd.index("--output")+1])
            self.assertNotEqual(dest,self.model)
            (dest/"context").mkdir(parents=True)
            for name in ("session.json","unified_manifest.json","context/context.bin"):
                (dest/name).write_bytes(b"original")
            return subprocess.CompletedProcess(cmd,0)
        with patch.object(onboard.subprocess,"run",side_effect=build) as convert:
            self.assertEqual(onboard.main(self.args),0)
            self.assertEqual(onboard.main(self.args),4)
            convert.assert_called_once()
            self.assertEqual((self.model/"context/context.bin").read_bytes(),b"original")

    def test_v73_host_defaults_to_fast_profile(self):
        captured = {}
        def build(cmd, **kwargs):
            captured["cmd"] = list(cmd)
            dest = Path(cmd[cmd.index("--output") + 1])
            (dest / "context").mkdir(parents=True)
            for name in ("session.json", "unified_manifest.json", "context/context.bin"):
                (dest / name).write_bytes(b"v73")
            return subprocess.CompletedProcess(cmd, 0)
        with patch.object(onboard, "detect_host_htp_arch", return_value="v73"), \
             patch.object(onboard.subprocess, "run", side_effect=build):
            self.assertEqual(onboard.main(self.args), 0)
        self.assertEqual(captured["cmd"][captured["cmd"].index("--profile") + 1], "fast")

    def test_icon_has_shell_sizes(self):
        raw=(overlay.NATIVE_DIR/"hexen.ico").read_bytes()
        zero,kind,count=struct.unpack_from("<HHH",raw)
        self.assertEqual((zero,kind),(0,1))
        sizes=set()
        for i in range(count):
            w,h,_,_,_,bits,length,offset=struct.unpack_from("<BBBBHHII",raw,6+i*16)
            self.assertEqual(w,h)
            self.assertEqual(bits,32)
            self.assertLessEqual(offset+length,len(raw))
            side = w or 256
            with Image.open(BytesIO(raw[offset:offset + length])) as frame:
                self.assertEqual(frame.format, "PNG")
                self.assertEqual(frame.size, (side, side))
                alpha = frame.getchannel("A")
                for x in (0, side - 1):
                    for y in (0, side - 1):
                        self.assertEqual(alpha.getpixel((x, y)), 0)
                self.assertGreater(alpha.getpixel((side // 2, side // 2)), 235)
            sizes.add(side)
        self.assertTrue({16, 20, 24, 28, 32, 36, 40, 44, 48, 56, 64, 96, 128, 256}.issubset(sizes))
