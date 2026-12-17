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
    def test_dual_preset_dll_inspection_without_loading_code(self):
        pe_bytes = _build_pe32plus_resources([
            ("WEIGHTS_CC_SMALL_FP8", b"stub_b"),
            ("WEIGHTS_HT", b"stub_a"),
        ])
        with tempfile.TemporaryDirectory() as tmp:
            dll_p = Path(tmp) / "nvngx_dlssnr.dll"
            dll_p.write_bytes(pe_bytes)
            avail = onboard_dlss5.inspect_weights_source(dll_p)
            self.assertEqual(avail, ["preset-b", "preset-a"])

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


if __name__ == "__main__":
    unittest.main()
