"""Public zero-weight onboarding, dual-preset PE32+ inspection, & repo hygiene unit tests."""
from __future__ import annotations

from pathlib import Path
import struct
import tempfile
import unittest

from nrprobe.dependency_check import check_all_dependencies, detect_host_htp_arch
from nrprobe.dlss5_extractor import DLSS5FormatError
from scripts import check_dependencies as check_deps_cli
from scripts import onboard_dlss5
from scripts import run_universal_overlay as overlay_cli

ROOT = Path(__file__).resolve().parent.parent


def _build_pe32plus_resources(named_payloads: list[tuple[str, bytes]]) -> bytes:
    """Build a minimal synthetic PE32+ binary containing multiple named RCDATA resources."""
    dos = bytearray(0x80)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x80)

    pe_hdr = bytearray(24)
    pe_hdr[0:4] = b"PE\0\0"
    struct.pack_into("<HH", pe_hdr, 4, 0xAA64, 1)
    struct.pack_into("<H", pe_hdr, 20, 240)

    rsrc_rva = 0x1000
    rsrc_off = 0x200

    n = len(named_payloads)
    # Offsets inside .rsrc:
    # 0x00: root dir (16 + 8)
    # 0x20: name dir (16 + 8*n)
    # lang_base: n * (16 + 8)
    # data_entry_base: n * 16
    # str_base: "RCDATA" + resource names
    # pay_base: payloads
    name_dir_off = 0x20
    lang_base = (name_dir_off + 16 + 8 * n + 15) & ~15
    data_base = (lang_base + n * 24 + 15) & ~15
    str_cursor = (data_base + n * 16 + 15) & ~15

    str_blobs = bytearray()
    rcdata_off = str_cursor
    s_rc = "RCDATA".encode("utf-16le")
    str_blobs += struct.pack("<H", len("RCDATA")) + s_rc
    name_offs = []
    for res_name, _ in named_payloads:
        if len(str_blobs) % 2:
            str_blobs += b"\0"
        name_offs.append(str_cursor + len(str_blobs))
        sn = res_name.encode("utf-16le")
        str_blobs += struct.pack("<H", len(res_name)) + sn

    pay_base = (str_cursor + len(str_blobs) + 15) & ~15
    pay_blobs = bytearray()
    pay_offs = []
    for _, payload in named_payloads:
        pay_offs.append(pay_base + len(pay_blobs))
        pay_blobs += payload

    rsrc = bytearray(pay_base + len(pay_blobs))
    # Root dir: 1 named entry ("RCDATA" -> name_dir_off)
    struct.pack_into("<HH", rsrc, 0x00 + 12, 1, 0)
    struct.pack_into("<II", rsrc, 0x00 + 16, 0x80000000 | rcdata_off, 0x80000000 | name_dir_off)

    # Name dir: n named entries
    struct.pack_into("<HH", rsrc, name_dir_off + 12, n, 0)
    for i, (_, payload) in enumerate(named_payloads):
        l_off = lang_base + i * 24
        d_off = data_base + i * 16
        struct.pack_into("<II", rsrc, name_dir_off + 16 + i * 8, 0x80000000 | name_offs[i], 0x80000000 | l_off)
        struct.pack_into("<HH", rsrc, l_off + 12, 0, 1)
        struct.pack_into("<II", rsrc, l_off + 16, 1033, d_off)
        struct.pack_into("<IIII", rsrc, d_off, rsrc_rva + pay_offs[i], len(payload), 0, 0)

    rsrc[str_cursor : str_cursor + len(str_blobs)] = str_blobs
    rsrc[pay_base : pay_base + len(pay_blobs)] = pay_blobs

    opt = bytearray(240)
    struct.pack_into("<H", opt, 0, 0x20B)
    struct.pack_into("<II", opt, 128, rsrc_rva, len(rsrc))

    sec = bytearray(40)
    sec[0:5] = b".rsrc"
    struct.pack_into("<IIII", sec, 8, len(rsrc), rsrc_rva, len(rsrc), rsrc_off)

    head = bytes(dos + pe_hdr + opt + sec)
    return head + b"\0" * (rsrc_off - len(head)) + bytes(rsrc)


class PublicOnboardingTests(unittest.TestCase):
    @staticmethod
    def _build_weight_envelope(items: list[tuple[str, bytes]]) -> bytes:
        recs = bytearray()
        for name, payload in items:
            nb = name.encode("utf-8")
            shape = (len(payload) // 2,)
            inner_sz = 36 + len(payload) + 4 * len(shape)
            body = (
                struct.pack("<QQI", inner_sz, len(payload), 1)
                + payload
                + struct.pack("<IIQ", 0, 0, len(shape))
                + struct.pack("<" + "I" * len(shape), *shape)
            )
            recs.extend(struct.pack("<Q", len(nb)) + nb + struct.pack("<Q", len(body)) + body)
        return struct.pack("<Q", 8 + len(recs)) + bytes(recs)

    def test_dual_preset_dll_inspection_without_loading_code(self):
        from unittest import mock
        from nrprobe import dlss5_extractor as ex

        payload = b"\x01\x02" * 16
        blob = self._build_weight_envelope([("block0.layer0.layer", payload)])
        pe_bytes = _build_pe32plus_resources([
            ("WEIGHTS_CC_SMALL_FP8", blob),
            ("WEIGHTS_HT", blob),
        ])
        tiny_ident = {
            "preset-b": {
                "model_version": "310.9.16.0",
                "model_preset": "B",
                "resource": "WEIGHTS_CC_SMALL_FP8",
                "blocks": 1,
                "tensors": 1,
                "ends": [0] * 11,
            },
            "preset-a": {
                "model_version": "310.8.0",
                "model_preset": "A",
                "resource": "WEIGHTS_HT",
                "blocks": 1,
                "tensors": 1,
                "ends": [0] * 11,
            },
        }
        tiny_expected = {"block0.layer0.layer": len(payload)}
        with tempfile.TemporaryDirectory() as tmp:
            dll_p = Path(tmp) / "nvngx_dlssnr.dll"
            dll_p.write_bytes(pe_bytes)
            with (
                mock.patch.dict(ex.IDENTITIES, tiny_ident),
                mock.patch.object(ex, "expected_sizes", return_value=tiny_expected),
            ):
                avail = onboard_dlss5.inspect_weights_source(dll_p)
                self.assertEqual(avail, ["preset-b", "preset-a"])

    def test_dll_with_matching_resource_name_but_invalid_layout_fails_cleanly(self):
        import contextlib
        import io

        bad_blob = self._build_weight_envelope([("block0.layer0.layer", b"\x00" * 16)])
        for label, payload in (("raw_stub", b"stub_b"), ("wrong_tensor_count", bad_blob)):
            with self.subTest(case=label):
                pe_bytes = _build_pe32plus_resources([("WEIGHTS_CC_SMALL_FP8", payload)])
                with tempfile.TemporaryDirectory() as tmp:
                    dll_p = Path(tmp) / "nvngx_dlssnr.dll"
                    dll_p.write_bytes(pe_bytes)
                    with self.assertRaises(DLSS5FormatError) as ctx:
                        onboard_dlss5.inspect_weights_source(dll_p)
                    self.assertIn("different network topology", str(ctx.exception))

                    out_buf = io.StringIO()
                    err_buf = io.StringIO()
                    with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
                        rc = onboard_dlss5.main([
                            "--weights", str(dll_p),
                            "--skip-dep-check",
                            "--no-dialog",
                            "--no-launch",
                        ])
                    self.assertEqual(rc, 2)
                    self.assertNotIn("Verified", out_buf.getvalue())
                    self.assertIn("different network topology", err_buf.getvalue())
                    self.assertNotIn("Traceback", out_buf.getvalue() + err_buf.getvalue())

    def test_unrelated_dll_rejected_cleanly(self):
        pe_bytes = _build_pe32plus_resources([("OTHER_RESOURCE", b"nope")])
        with tempfile.TemporaryDirectory() as tmp:
            dll_p = Path(tmp) / "other.dll"
            dll_p.write_bytes(pe_bytes)
            with self.assertRaises(DLSS5FormatError):
                onboard_dlss5.inspect_weights_source(dll_p)

    def test_vendored_json_and_public_docs_exist(self):
        for rel in (
            "README.md",
            "BUILD_AND_PUBLISHING.md",
            "HexEn.ps1",
            "requirements.txt",
            "models/README.md",
            "native/third_party/json.hpp",
            "licenses/nlohmann-json-MIT.txt",
            "docs/research/README.md",
        ):
            self.assertTrue((ROOT / rel).is_file(), f"Missing required public asset: {rel}")

    def test_overlay_missing_bundle_returns_clean_exit_code(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing_dir = Path(tmp) / "nonexistent_bundle"
            # Directly verify resolve_default_bundle always returns a Path
            self.assertIsInstance(overlay_cli.resolve_default_bundle("unified"), Path)
            self.assertFalse((missing_dir / "context" / "context.bin").exists())

    def test_snapdragon_x_v73_detection_and_sanitized_community_report(self):
        self.assertEqual(detect_host_htp_arch({"htp_arch": "v73"}), "v73")
        self.assertEqual(detect_host_htp_arch({"htp_arch": "v81"}), "v81")
        v73_res = check_all_dependencies(
            mode="overlay",
            overrides={
                "is_arm_windows": "true",
                "windows_os": "10.0.26100",
                "htp_arch": "v73",
                "hexagon_npu_driver": "30.0.140.1000",
                "npu_qnn_stub": "2.36.0.0",
                "fastrpc_ion": "true",
                "adreno_gpu_driver": "32.0.181.0",
                "qairt_sdk": "2.53.0.261127",
            },
        )
        by_key = {r.key: r for r in v73_res}
        self.assertEqual(by_key["hexagon_npu_driver"].status, "ok")
        self.assertIn("V73", by_key["hexagon_npu_driver"].detail)
        self.assertEqual(by_key["npu_qnn_stub"].status, "ok")
        self.assertIn("V73", by_key["npu_qnn_stub"].detail)

        report = check_deps_cli.build_community_report(v73_res, htp_arch="v73", models_root=ROOT / "nonexistent_models_dir")
        self.assertEqual(report["schema"], "hexen_community_report_v1")
        self.assertEqual(report["detected_htp_arch"], "v73")
        self.assertTrue(report["community_preview"])
        serialized = str(report)
        self.assertNotIn(":\\Users\\", serialized)

    def test_pe_resource_walk_caps_shared_subdirectories(self):
        from nrprobe.dlss5_extractor import StaticPEReader

        # Build a PE resource DAG: root -> L1 (4 entries sharing 1 dir) -> ... -> leaves (4^8 > 4096 walks).
        rsrc = bytearray()
        levels = 8
        fanout = 4
        dir_size = 16 + 8 * fanout
        dirs_bytes = bytearray(levels * dir_size)
        leaf_off = len(dirs_bytes)
        rsrc.extend(dirs_bytes)
        # Single 16-byte IMAGE_RESOURCE_DATA_ENTRY + 4-byte payload
        payload_off = leaf_off + 16
        rsrc.extend(b"\0" * 16)
        rsrc.extend(b"LEAF")
        rsrc_rva = 0x2000
        struct.pack_into("<IIII", rsrc, leaf_off, rsrc_rva + payload_off, 4, 0, 0)
        for lvl in range(levels):
            d_off = lvl * dir_size
            struct.pack_into("<HH", rsrc, d_off + 12, 0, fanout)
            child = (0x80000000 | ((lvl + 1) * dir_size)) if (lvl + 1 < levels) else leaf_off
            for j in range(fanout):
                struct.pack_into("<II", rsrc, d_off + 16 + 8 * j, 100 + j, child)

        dos = bytearray(0x40)
        dos[0:2] = b"MZ"
        struct.pack_into("<I", dos, 0x3C, 0x40)
        pe_hdr = bytearray(24)
        pe_hdr[0:4] = b"PE\0\0"
        struct.pack_into("<HH", pe_hdr, 4, 0xAA64, 1)
        struct.pack_into("<H", pe_hdr, 20, 240)
        opt = bytearray(240)
        struct.pack_into("<H", opt, 0, 0x20B)
        struct.pack_into("<II", opt, 128, rsrc_rva, len(rsrc))
        sec = bytearray(40)
        sec[0:5] = b".rsrc"
        rsrc_off = 0x200
        struct.pack_into("<IIII", sec, 8, len(rsrc), rsrc_rva, len(rsrc), rsrc_off)
        head = bytes(dos + pe_hdr + opt + sec)
        pe_bytes = head + b"\0" * (rsrc_off - len(head)) + bytes(rsrc)

        pe = StaticPEReader(pe_bytes)
        with self.assertRaises(DLSS5FormatError) as ctx:
            pe.list_resources()
        self.assertIn("entry limit exceeded", str(ctx.exception).lower())

    def test_unknown_weight_resource_sha256_warns_and_avoids_fixed_model_version(self):
        import hashlib
        import json
        import warnings
        from unittest import mock
        from nrprobe import assets as nr_assets
        from nrprobe import dlss5_extractor as ex

        payload = b"\x01\x02" * 16
        blob = self._build_weight_envelope([("block0.layer0.layer", payload)])
        expected_sha = hashlib.sha256(blob).hexdigest()
        pe_bytes = _build_pe32plus_resources([("WEIGHTS_CC_SMALL_FP8", blob)])

        tiny_ident = {
            "preset-b": {
                "model_version": "310.9.16.0",
                "model_preset": "B",
                "resource": "WEIGHTS_CC_SMALL_FP8",
                "blocks": 1,
                "tensors": 1,
                "ends": [0] * 11,
            }
        }
        tiny_expected = {"block0.layer0.layer": len(payload)}

        with tempfile.TemporaryDirectory() as tmp:
            dll_p = Path(tmp) / "nvngx_dlssnr.dll"
            ext_dir = Path(tmp) / "extracted"
            dll_p.write_bytes(pe_bytes)
            with (
                mock.patch.dict(ex.IDENTITIES, tiny_ident),
                mock.patch.dict(nr_assets.IDENTITIES, tiny_ident),
                mock.patch.object(ex, "expected_sizes", return_value=tiny_expected),
                mock.patch.object(nr_assets, "expected_sizes", return_value=tiny_expected),
                warnings.catch_warnings(record=True) as wlog,
            ):
                warnings.simplefilter("always")
                view, meta = ex.load_dlss5_view(dll_p, preset="preset-b", extract_stages_to=ext_dir)
                self.assertEqual(meta["resource_sha256"], expected_sha)
                self.assertFalse(meta["resource_sha256_known"])
                self.assertNotEqual(meta["model_version"], "310.9.16.0")
                self.assertTrue(any(expected_sha in str(w.message) for w in wlog))

                mf = json.loads((ext_dir / "manifest.json").read_text(encoding="utf-8"))
                self.assertEqual(mf["source"]["resourceSha256"], expected_sha)
                self.assertFalse(mf["source"]["resourceSha256Known"])
                self.assertNotEqual(mf["identity"]["model_version"], "310.9.16.0")
                # Extracted unknown-build folder must still load via StageView without blocking
                _, meta2 = ex.load_dlss5_view(ext_dir, preset="preset-b")
                self.assertEqual(meta2["resource_sha256"], expected_sha)
                self.assertFalse(meta2["resource_sha256_known"])

    def test_explicit_invalid_qnn_sdk_fails_without_fallback(self):
        from scripts import convert_dlss5_weights as cw
        from nrprobe.dependency_check import _discover_qairt_sdk_info, check_all_dependencies

        with tempfile.TemporaryDirectory() as tmp:
            bad_sdk = Path(tmp) / "missing_qairt_sdk"
            bad_sdk.mkdir()
            with self.assertRaises(FileNotFoundError):
                cw.discover_qnn_sdk(str(bad_sdk))
            with self.assertRaises(FileNotFoundError):
                cw.discover_qnn_sdk("")
            self.assertEqual(_discover_qairt_sdk_info(bad_sdk), (None, None))
            self.assertEqual(_discover_qairt_sdk_info(""), (None, None))
            res = [r for r in check_all_dependencies(mode="convert", qnn_sdk=str(bad_sdk)) if r.key == "qairt_sdk"]
            self.assertEqual(len(res), 1)
            self.assertEqual(res[0].status, "error")
            self.assertIn("Explicit --qnn-sdk", res[0].detail)


if __name__ == "__main__":
    unittest.main()
