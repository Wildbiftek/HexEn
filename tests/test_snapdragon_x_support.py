"""Weight-free Python & Native ARM64 C++ tests for Snapdragon X (V73) support and succinct telemetry."""
from __future__ import annotations

import io
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import Mock, patch

from nrprobe.dependency_check import (
    check_all_dependencies,
    detect_host_htp_arch,
    is_snapdragon_x_v73_cpu_name,
)
from scripts import check_dependencies as check_cli
from scripts import run_universal_overlay as overlay_cli

ROOT = Path(__file__).resolve().parent.parent


class SnapdragonXSupportTests(unittest.TestCase):
    def test_snapdragon_x_sku_cpu_brand_detection(self) -> None:
        v73_skus = (
            "Snapdragon(R) X Elite - X1E80100 - Qualcomm(R) Oryon(TM) CPU",
            "Snapdragon(R) X Elite - X1E78100 - Qualcomm(R) Oryon(TM) CPU",
            "Snapdragon(R) X Plus - X1P64100 - Qualcomm(R) Oryon(TM) CPU",
            "Snapdragon(R) XPlus - X1P42100 - Qualcomm(R) Oryon(TM) CPU",
            "Snapdragon(R) X - X126100 - Qualcomm(R) Oryon(TM) CPU",
            "Snapdragon(R) X - X1-26-100 - Qualcomm(R) Oryon(TM) CPU",
        )
        for name in v73_skus:
            with self.subTest(cpu=name):
                self.assertTrue(is_snapdragon_x_v73_cpu_name(name))
                self.assertEqual(detect_host_htp_arch({"cpu_name": name}), "v73")

        non_v73_skus = (
            "Snapdragon(R) X2 Elite Extreme - X2E88100 - Qualcomm(R) Oryon(TM) CPU",
            "Snapdragon(R) X2 Plus - X2P64100",
            "AMD Ryzen 9 7950X",
            "Intel(R) Core(TM) Ultra 7 258V",
            "",
        )
        for name in non_v73_skus:
            with self.subTest(cpu=name):
                self.assertFalse(is_snapdragon_x_v73_cpu_name(name))
                self.assertEqual(detect_host_htp_arch({"cpu_name": name}), "v81")

    def test_bundle_architecture_mismatch_is_flagged_with_https_remedy(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bdir = Path(tmp) / "dlss5_presetb_unified"
            bdir.mkdir(parents=True)
            (bdir / "unified_manifest.json").write_text(
                json.dumps({"preset": "preset-b", "target_htp_arch": "v81", "graphs": []}),
                encoding="utf-8",
            )
            res = check_all_dependencies(
                mode="overlay",
                bundle_dir=bdir,
                overrides={
                    "is_arm_windows": "true",
                    "windows_os": "10.0.26100",
                    "htp_arch": "v73",
                    "hexagon_npu_driver": "30.0.142.0",
                    "npu_qnn_stub": "2.36.0.0",
                    "fastrpc_ion": "true",
                    "adreno_gpu_driver": "32.0.181.0",
                    "qairt_sdk": "2.53.0.261127",
                },
            )
            by_key = {r.key: r for r in res}
            self.assertIn("bundle_htp_arch", by_key)
            self.assertEqual(by_key["bundle_htp_arch"].status, "error")
            self.assertTrue(by_key["bundle_htp_arch"].remedy_url.startswith("https://"))
            self.assertIn("V81", by_key["bundle_htp_arch"].detail)
            self.assertIn("V73", by_key["bundle_htp_arch"].detail)

            # Same-arch bundle produces no mismatch error
            (bdir / "unified_manifest.json").write_text(
                json.dumps({"preset": "preset-b", "target_htp_arch": "v73", "graphs": []}),
                encoding="utf-8",
            )
            res_ok = check_all_dependencies(
                mode="overlay",
                bundle_dir=bdir,
                overrides={
                    "is_arm_windows": "true",
                    "windows_os": "10.0.26100",
                    "htp_arch": "v73",
                    "hexagon_npu_driver": "30.0.142.0",
                    "npu_qnn_stub": "2.36.0.0",
                    "fastrpc_ion": "true",
                    "adreno_gpu_driver": "32.0.181.0",
                    "qairt_sdk": "2.53.0.261127",
                },
            )
            self.assertNotIn("bundle_htp_arch", {r.key for r in res_ok})

    @unittest.skipUnless(os.name == "nt", "Win32 tray")
    def test_tray_start_recognizes_v73_ready_and_emits_telemetry_on_crash(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            def launch_v73(*args, **kw):
                kw["stdout"].write(b"[overlay] Hexagon V73 ready: graph=dlss5_unified_ladder\n")
                kw["stdout"].flush()
                return Mock(poll=lambda: None)

            with patch.object(overlay_cli, "OUT_DIR", Path(tmp)), patch.object(subprocess, "Popen", side_effect=launch_v73):
                self.assertEqual(overlay_cli._start_tray(["overlay.exe", "--tray"], None), 0)

            with patch.object(overlay_cli, "OUT_DIR", Path(tmp)), \
                 patch.object(subprocess, "Popen", return_value=Mock(poll=lambda: 1)), \
                 patch.object(check_cli, "emit_failure_telemetry") as emit:
                self.assertEqual(overlay_cli._start_tray(["overlay.exe", "--tray"], None), 1)
                emit.assert_called_once()
                self.assertEqual(emit.call_args.args[0], "tray_startup")

    def test_error_classification_and_succinct_sanitized_forum_telemetry(self) -> None:
        cases = [
            ("overlay_run", "contextCreateFromBinary QNN=14001", None, "v73", None, "qnn_skel_catalog"),
            ("overlay_run", "Bundle architecture mismatch", None, "v73", "v81", "arch_mismatch"),
            ("overlay_run", "deviceCreate failed QNN=1002", None, "v73", None, "qnn_device_open"),
            ("overlay_run", "Access violation", -1073741819, "v73", None, "qnn_device_open"),
            ("convert_compile", "graphFinalize vtcm exceeded", 1, "v73", None, "qnn_vtcm_resource"),
            ("overlay_run", "WGC attach failed HRESULT=0x80070005", 1, "v73", None, "capture_or_display"),
        ]
        for stage, err, ec, arch, barch, expected_cat in cases:
            with self.subTest(cat=expected_cat):
                diag = check_cli.classify_failure(stage, err, exit_code=ec, htp_arch=arch, bundle_arch=barch)
                self.assertEqual(diag["category"], expected_cat)
                self.assertTrue(diag["summary"])
                self.assertTrue(diag["remedy"])

        fake_home = "C:" + "\\Users\\" + "SampleTester\\Desktop\\nvngx_dlssnr.dll"
        buf = io.StringIO()
        with tempfile.TemporaryDirectory() as tmp:
            diag_dir = Path(tmp) / "diag"
            snippet, saved_md = check_cli.emit_failure_telemetry(
                "overlay_run",
                f"contextCreateFromBinary QNN=14001 while loading {fake_home}",
                exit_code=1,
                models_root=Path(tmp) / "no_models",
                diag_dir=diag_dir,
                overrides={
                    "is_arm_windows": "true",
                    "windows_os": "10.0.26100",
                    "cpu_name": "Snapdragon(R) X Elite - X1E80100 - Qualcomm(R) Oryon(TM) CPU",
                    "logical_cpus": "12",
                    "htp_arch": "v73",
                    "hexagon_npu_driver": "30.0.142.0",
                    "npu_qnn_stub": "2.36.0.0",
                    "fastrpc_ion": "true",
                    "adreno_gpu_driver": "31.0.96.0",
                    "qairt_sdk": "2.53.0.261127",
                },
                stream=buf,
            )
            self.assertIsNotNone(saved_md)
            self.assertTrue(saved_md.is_file())
            self.assertTrue((diag_dir / "hexen_community_report.json").is_file())
            lines = [ln for ln in snippet.strip().splitlines() if ln.strip()]
            self.assertEqual(lines[0], "```text")
            self.assertEqual(lines[-1], "```")
            self.assertLessEqual(len(lines), 16)
            self.assertIn("Hexagon V73 (Snapdragon X Preview)", snippet)
            self.assertIn("X1E80100", snippet)
            self.assertIn("[qnn_skel_catalog]", snippet)
            self.assertIn("<USER_HOME>", snippet)
            self.assertNotIn("SampleTester", snippet)
            self.assertNotIn(":\\Users\\", snippet)

            parsed = json.loads((diag_dir / "hexen_community_report.json").read_text(encoding="utf-8"))
            self.assertEqual(parsed["schema"], "hexen_community_report_v1")
            self.assertEqual(parsed["detected_htp_arch"], "v73")
            self.assertTrue(parsed["community_preview"])
            self.assertNotIn("SampleTester", json.dumps(parsed))

    def test_native_cpp_snapdragon_x_helpers_and_raw_partition_fallback(self) -> None:
        compiler = overlay_cli._discover_compiler()
        qnn_inc = overlay_cli._discover_qnn_include()
        if not compiler.is_file() or not (qnn_inc / "QnnInterface.h").is_file():
            self.skipTest("Native ARM64 clang++ or QAIRT headers unavailable")

        cpp_src = r"""
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
#include "QnnInterface.h"
#include "qnn_dep_check.hpp"
#include "qnn_ion_shm.hpp"
#include "qnn_partition.hpp"

static int g_stage_calls = 0;
static Qnn_ErrorHandle_t mock_graph_exec(Qnn_GraphHandle_t, const Qnn_Tensor_t* ins, uint32_t ni,
                                         Qnn_Tensor_t* outs, uint32_t no,
                                         Qnn_ProfileHandle_t, Qnn_SignalHandle_t) {
    if (!ins || !outs || ni == 0 || no == 0) return QNN_COMMON_ERROR_INVALID_ARGUMENT;
    if (ins[0].v1.memType != QNN_TENSORMEMTYPE_RAW || outs[0].v1.memType != QNN_TENSORMEMTYPE_RAW)
        return QNN_COMMON_ERROR_INVALID_ARGUMENT;
    const auto* src = static_cast<const uint16_t*>(ins[0].v1.clientBuf.data);
    auto* dst = static_cast<uint16_t*>(outs[0].v1.clientBuf.data);
    if (!src || !dst || ins[0].v1.clientBuf.dataSize < 16 || outs[0].v1.clientBuf.dataSize < 16)
        return QNN_COMMON_ERROR_INVALID_ARGUMENT;
    for (size_t i = 0; i < 8; ++i) dst[i] = uint16_t(src[i] + 10u);
    ++g_stage_calls;
    return QNN_SUCCESS;
}

static Qnn_ErrorHandle_t mock_graph_retrieve(Qnn_ContextHandle_t, const char*, Qnn_GraphHandle_t* out) {
    *out = reinterpret_cast<Qnn_GraphHandle_t>(0x1234);
    return QNN_SUCCESS;
}

int main() {
    // 1. Snapdragon X SKU classification
    assert(qnn_dep_check::is_snapdragon_x_v73_cpu_name("Snapdragon(R) X Elite - X1E80100 - Qualcomm(R) Oryon(TM) CPU"));
    assert(qnn_dep_check::is_snapdragon_x_v73_cpu_name("Snapdragon(R) X Plus - X1P64100"));
    assert(qnn_dep_check::is_snapdragon_x_v73_cpu_name("Snapdragon(R) X - X126100"));
    assert(!qnn_dep_check::is_snapdragon_x_v73_cpu_name("Snapdragon(R) X2 Elite Extreme - X2E88100"));
    assert(!qnn_dep_check::is_snapdragon_x_v73_cpu_name("AMD Ryzen 9"));

    // 2. Sanitizer & Error classification + succinct forum card
    const std::string fake_p = std::string("C:") + "\\Users\\" + "SampleUser\\Desktop\\model.bin";
    const std::string clean = qnn_dep_check::sanitize_for_community("Failed loading " + fake_p);
    assert(clean.find("SampleUser") == std::string::npos);
    assert(clean.find("<USER_HOME>") != std::string::npos);

    auto d1 = qnn_dep_check::classify_hexen_error("overlay_worker", "contextCreateFromBinary QNN=14001", 73u, "v73");
    assert(d1.category == "qnn_skel_catalog");
    auto d2 = qnn_dep_check::classify_hexen_error("overlay_worker", "Bundle architecture mismatch", 73u, "v81");
    assert(d2.category == "arch_mismatch");
    auto d3 = qnn_dep_check::classify_hexen_error("qnn_compile", "graphFinalize vtcm failed", 73u, "v73");
    assert(d3.category == "qnn_vtcm_resource");

    qnn_dep_check::HostTelemetrySnapshot snap{};
    snap.utc_iso = "2026-12-17T21:00Z";
    snap.cpu_brand = "Snapdragon(R) X Elite - X1E80100";
    snap.logical_cpus = 12;
    snap.native_arm64 = true;
    snap.windows_ver = "10.0.26100";
    snap.ds_htp_arch = 73u;
    snap.eff_htp_arch = 73u;
    snap.npu_driver_ver = "30.0.142.0";
    snap.stub_ver = "2.36.0.0";
    snap.has_ion_dll = true;
    snap.gpu_driver_ver = "31.0.96.0";
    snap.qairt_ver = "2.53.0.261127";
    snap.has_matching_skel_cat = true;

    qnn_dep_check::DiagnosticContext dctx{};
    dctx.stage = "overlay_worker";
    dctx.error_text = "contextCreateFromBinary QNN=14001 in " + fake_p;
    dctx.bundle_name = "dlss5_presetb_unified";
    dctx.bundle_preset = "preset-b";
    dctx.bundle_arch = "v73";
    dctx.runtime_htp_arch = 73u;
    const std::string card = qnn_dep_check::format_succinct_forum_card(snap, dctx);
    assert(card.find("Hexagon V73 (Snapdragon X Preview)") != std::string::npos);
    assert(card.find("SampleUser") == std::string::npos);
    assert(card.find("<USER_HOME>") != std::string::npos);
    size_t lines = 0;
    for (char c : card) if (c == '\n') ++lines;
    assert(lines >= 9 && lines <= 16);

    // 3. QnnPartition::bind_raw() non-ION fallback across 2 stages
    uint32_t dims[4] = {1, 2, 2, 2};
    auto make_t = [&](const char* name, uint32_t id, Qnn_TensorType_t type) {
        Qnn_Tensor_t t = QNN_TENSOR_INIT;
        t.v1.name = name;
        t.v1.id = id;
        t.v1.type = type;
        t.v1.dataType = QNN_DATATYPE_UFIXED_POINT_16;
        t.v1.rank = 4;
        t.v1.dimensions = dims;
        t.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
        t.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
        t.v1.quantizeParams.scaleOffsetEncoding = {0.01f, 0};
        return t;
    };
    QnnPartition part({"p0", "p1"}, "partition-test");
    Qnn_Tensor_t p0_in = make_t("b0_in", 1, QNN_TENSOR_TYPE_APP_WRITE);
    Qnn_Tensor_t p0_out = make_t("mid", 2, QNN_TENSOR_TYPE_APP_READ);
    Qnn_Tensor_t p1_in = make_t("mid", 2, QNN_TENSOR_TYPE_APP_WRITE);
    Qnn_Tensor_t p1_out = make_t("b30_end", 3, QNN_TENSOR_TYPE_APP_READ);
    part.inspect("p0", &p0_in, 1, &p0_out, 1);
    part.inspect("p1", &p1_in, 1, &p1_out, 1);

    QNN_INTERFACE_VER_TYPE api{};
    api.graphRetrieve = mock_graph_retrieve;
    api.graphExecute = mock_graph_exec;
    part.retrieve(api, nullptr);
    part.bind_raw();
    assert(part.is_raw_mode());

    std::vector<uint16_t> in_buf(8, 5u), out_buf(8, 0u);
    Qnn_Tensor_t ext_in = p0_in;
    ext_in.v1.memType = QNN_TENSORMEMTYPE_RAW;
    ext_in.v1.clientBuf = {in_buf.data(), uint32_t(in_buf.size() * 2)};
    Qnn_Tensor_t ext_out = p1_out;
    ext_out.v1.memType = QNN_TENSORMEMTYPE_RAW;
    ext_out.v1.clientBuf = {out_buf.data(), uint32_t(out_buf.size() * 2)};

    const auto rc = part.execute(api, &ext_in, &ext_out);
    assert(rc == QNN_SUCCESS);
    assert(g_stage_calls == 2);
    for (uint16_t v : out_buf) assert(v == 25u); // 5 + 10 (p0) + 10 (p1)
    std::cout << "NATIVE_SNAPDRAGON_X_OK\n";
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            src_p = Path(tmp) / "test_snapx.cpp"
            exe_p = Path(tmp) / "test_snapx.exe"
            src_p.write_text(cpp_src, encoding="utf-8")
            cmd = [
                str(compiler),
                "-std=c++17",
                "-O2",
                "-static",
                "-D_WIN32_WINNT=0x0A00",
                f"-I{qnn_inc}",
                f"-I{ROOT / 'native'}",
                str(src_p),
                "-o",
                str(exe_p),
                "-lversion",
                "-ladvapi32",
            ]
            comp = subprocess.run(cmd, cwd=str(ROOT), capture_output=True, text=True)
            self.assertEqual(comp.returncode, 0, f"Compile failed:\n{comp.stderr}")
            run = subprocess.run([str(exe_p)], cwd=str(ROOT), capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stderr}")
            self.assertIn("NATIVE_SNAPDRAGON_X_OK", run.stdout)

    def test_forum_cli_and_native_diag_report_zero_personal_paths(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            exe = overlay_cli.EXE_PATH if overlay_cli.EXE_PATH.is_file() else overlay_cli.PORTABLE_BIN_EXE
            if exe.is_file():
                out_md = Path(tmp) / "native_diag.md"
                res = subprocess.run(
                    [str(exe), "--diag-report", str(out_md)],
                    cwd=str(ROOT),
                    capture_output=True,
                    text=True,
                    timeout=15,
                    check=True,
                )
                self.assertIn("```text", res.stdout)
                self.assertIn("HexEn Diagnostic", res.stdout)
                self.assertNotIn(":\\Users\\", res.stdout)
                self.assertTrue(out_md.is_file())
                self.assertTrue((Path(tmp) / "native_diag.json").is_file())
                j = json.loads((Path(tmp) / "native_diag.json").read_text(encoding="utf-8"))
                self.assertEqual(j["schema"], "hexen_community_report_v1")
                self.assertNotIn(":\\Users\\", json.dumps(j))


if __name__ == "__main__":
    unittest.main()
