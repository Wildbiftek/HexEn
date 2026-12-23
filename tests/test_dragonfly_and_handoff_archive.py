"""Unit tests for Dragonfly V81 liveness/partition abstractions, profile gates, and transactional handoff archival."""
from __future__ import annotations

import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from scripts import convert_dlss5_weights as conv
from scripts import dragonfly_v81 as df
from scripts import handoff_report as hr

ROOT = Path(__file__).resolve().parent.parent


def _make_chain_graph(
    *,
    num_ops: int = 80,
    h: int = 224,
    w: int = 384,
    c: int = 32,
    bits: int = 16,
    add_long_skip: bool = False,
    add_rank5_transpose: bool = False,
    prefix: str = "b00",
):
    nodes, ts = [], []

    def add_t(name, role, t_bits, dims):
        ts.append([name, role, str(t_bits), "0", "0.05", "128", str(len(dims)), *map(str, dims), "-"])
        return len(ts) - 1

    x = add_t("b0_in", "1", bits, (1, h, w, c))
    first_x = x
    for i in range(num_ops):
        if i == num_ops - 1 and add_long_skip:
            out = add_t(f"{prefix}_add_{i}", "2", bits, (1, h, w, c))
            nodes.append({"name": f"{prefix}_add_{i}", "type": "ElementWiseAdd", "inputs": [x, first_x], "outputs": [out], "params": []})
            x = out
            continue
        if i == 2 and add_rank5_transpose:
            r5 = add_t(f"{prefix}_r5", "0", bits, (1, 8, h // 8, w, c))
            nodes.append({"name": f"{prefix}_r5", "type": "Reshape", "inputs": [x], "outputs": [r5], "params": []})
            t5 = add_t(f"{prefix}_t5", "0", bits, (1, h // 8, 8, w, c))
            nodes.append({
                "name": f"{prefix}_t5",
                "type": "Transpose",
                "inputs": [r5],
                "outputs": [t5],
                "params": [{"name": "perm", "values": [0, 2, 1, 3, 4], "shape": [5], "kind": "tensor_u32"}],
            })
            r4 = add_t(f"{prefix}_r4", "0", bits, (1, h, w, c))
            nodes.append({"name": f"{prefix}_r4", "type": "Reshape", "inputs": [t5], "outputs": [r4], "params": []})
            x = r4
            continue
        role = "2" if i == num_ops - 1 else "0"
        out = add_t(f"{prefix}_op_{i}", role, bits, (1, h, w, c))
        nodes.append({"name": f"{prefix}_op_{i}", "type": "Convert", "inputs": [x], "outputs": [out], "params": []})
        x = out
    return nodes, ts


class TestDragonflyV81Abstractions(unittest.TestCase):
    def test_target_spec_defaults(self):
        spec = df.V81_TARGET
        self.assertEqual(spec.arch, 81)
        self.assertEqual(spec.vtcm_bytes, 8 * 1024 * 1024)
        self.assertEqual(spec.usable_vtcm_bytes, 8 * 1024 * 1024 - 256 * 1024)
        self.assertEqual(spec.hvx_workers, 8)
        self.assertEqual(spec.hvx_beside_hmx, 7)

    def test_vtcm_liveness_detects_long_skip_and_colive_growth(self):
        ns_base, ts_base = _make_chain_graph(num_ops=70, h=288, w=512, c=32, bits=16, add_long_skip=False)
        ns_skip, ts_skip = _make_chain_graph(num_ops=70, h=288, w=512, c=32, bits=16, add_long_skip=True)
        liv_base = df.analyze_vtcm_liveness(ns_base, ts_base)
        liv_skip = df.analyze_vtcm_liveness(ns_skip, ts_skip)
        self.assertGreater(liv_skip["peak_raw_bytes"], liv_base["peak_raw_bytes"])
        self.assertGreaterEqual(len(liv_skip["long_live_skips"]), 1)
        self.assertEqual(liv_skip["long_live_skips"][0]["name"], "b0_in")

    def test_score_schedule_penalizes_rank5_transpose_and_o3_cliff(self):
        ns_clean, ts_clean = _make_chain_graph(num_ops=12, h=128, w=128, c=32, bits=8, add_rank5_transpose=False)
        ns_r5, ts_r5 = _make_chain_graph(num_ops=12, h=128, w=128, c=32, bits=8, add_rank5_transpose=True)
        sc_clean = df.score_schedule(ns_clean, ts_clean, opt_level=3)
        sc_r5 = df.score_schedule(ns_r5, ts_r5, opt_level=3)
        self.assertEqual(sc_clean["rank5_transposes"], 0)
        self.assertEqual(sc_r5["rank5_transposes"], 1)
        self.assertGreater(sc_r5["composite_score"], sc_clean["composite_score"] + 1000.0)

    def test_partition_recommender_monolithic_vs_heterogeneous(self):
        ns_small, ts_small = _make_chain_graph(num_ops=20, h=224, w=384, c=32, bits=8)
        rec_small = df.recommend_partition_plan(ns_small, ts_small, opt_level=3)
        self.assertEqual(rec_small["strategy"], "monolithic_o3")
        self.assertEqual(rec_small["recommended_cuts"], [])

        ns_big, ts_big = _make_chain_graph(num_ops=20, h=360, w=640, c=32, bits=16, prefix="b70")
        rec_o2 = df.recommend_partition_plan(ns_big, ts_big, opt_level=2)
        self.assertEqual(rec_o2["strategy"], "heterogeneous_o3_edges_o2_core")
        self.assertEqual(rec_o2["recommended_cuts"], [0, 4, 8, 61, 65, 69])

    def test_convert_dlss5_weights_unlocks_all_profiles_and_v81_lint(self):
        src = Path(conv.__file__).read_text(encoding="utf-8")
        # Ensure tuned_strips and partition_preseta_a640 are no longer gated solely to unified/W4.
        self.assertNotIn('profile_name == "unified" and not include_4k_tiled', src)
        self.assertIn("dragonfly_v81.lint_graph(", src)
        self.assertIn('"v81_lint_ok": True', src)
        self.assertIn('"v81_peak_colive_mib"', src)
        self.assertIn("--finalize-order", src)
        self.assertIn("--htp-arch", src)

    def test_v73_target_spec_and_partition_ion_footprint_audit(self):
        v73 = df.get_target_spec("v73", vtcm_mb=4)
        self.assertEqual(v73.arch, 73)
        self.assertEqual(v73.hvx_workers, 4)
        self.assertEqual(v73.hvx_beside_hmx, 3)
        self.assertEqual(v73.vtcm_bytes, 4 * 1024 * 1024)

        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            stage_specs = [
                ("p0", [("b0_in", "1", (1, 360, 640, 32)), ("e0", "2", (1, 180, 320, 64))]),
                ("p1", [("e0", "1", (1, 180, 320, 64)), ("e1", "2", (1, 90, 160, 128))]),
                ("p2", [("e1", "1", (1, 90, 160, 128)), ("e2", "2", (1, 90, 160, 128))]),
                ("p3", [("e2", "1", (1, 90, 160, 128)), ("e3", "2", (1, 180, 320, 64))]),
                ("p4", [("e3", "1", (1, 180, 320, 64)), ("b70_end", "2", (1, 360, 640, 4))]),
            ]
            dirs = []
            for sname, tlist in stage_specs:
                sd = root / sname
                sd.mkdir()
                lines = [f"{nm} {role} 16 0 0.05 128 4 {' '.join(map(str, dims))} -\n" for nm, role, dims in tlist]
                (sd / "tensors.txt").write_text("".join(lines), encoding="utf-8")
                (sd / "graph.json").write_text(json.dumps([
                    {"name": f"{sname}_op", "type": "Convert", "inputs": [0], "outputs": [1], "params": []}
                ]), encoding="utf-8")
                dirs.append(sd)
            audit = df.audit_partition_ion_footprint(dirs)
            self.assertEqual(audit["stage_count"], 5)
            self.assertEqual(audit["reused_ion_slots"], 1)
            self.assertGreater(audit["saved_ion_bytes"], 0)
            self.assertEqual(audit["logical_edge_bytes"] - audit["allocated_ion_bytes"], audit["saved_ion_bytes"])


class TestTransactionalHandoffArchival(unittest.TestCase):
    def test_ingest_backup_root_dedup_and_tamper_detection(self):
        with tempfile.TemporaryDirectory() as td:
            fake_root = Path(td) / "repo"
            archive_dir = fake_root / "results" / "handoffs"
            fake_root.mkdir(parents=True, exist_ok=True)

            # 1. Create a stray root handoff.md and transactionally back it up.
            root_handoff = fake_root / "handoff.md"
            payload1 = "# External Agent Handoff\n\nWork completed on pacing.\n"
            root_handoff.write_text(payload1, encoding="utf-8")

            backed = hr.backup_root_handoff(root=fake_root, archive_dir=archive_dir, agent="codex")
            self.assertEqual(len(backed), 1)
            self.assertEqual(backed[0]["tag"], "v0001")
            self.assertTrue(backed[0]["source_removed"])
            self.assertFalse(root_handoff.exists())
            self.assertTrue((archive_dir / "LATEST.md").is_file())
            self.assertEqual((archive_dir / "LATEST.md").read_text(encoding="utf-8"), payload1)

            # 2. Re-ingesting identical bytes deduplicates cleanly without creating v0002.
            dup_src = fake_root / "dup.md"
            dup_src.write_text(payload1, encoding="utf-8")
            e_dup = hr.ingest_handoff_file(dup_src, archive_dir=archive_dir, agent="codex", root=fake_root)
            self.assertTrue(e_dup["deduplicated"])
            self.assertEqual(e_dup["tag"], "v0001")

            # 3. New content archives monotonically as v0002 without overwriting v0001.
            src2 = fake_root / "handoff_v2.md"
            payload2 = "# Session 2 Handoff\n\nElastic Sync verified.\n"
            src2.write_text(payload2, encoding="utf-8")
            e2 = hr.ingest_handoff_file(src2, archive_dir=archive_dir, agent="antigravity", note="step2", root=fake_root)
            self.assertFalse(e2["deduplicated"])
            self.assertEqual(e2["tag"], "v0002")
            self.assertEqual((archive_dir / "LATEST.md").read_text(encoding="utf-8"), payload2)
            self.assertTrue((archive_dir / backed[0]["md_file"]).is_file())

            # 4. Cryptographic verification passes on clean archive.
            ver_ok = hr.verify_archive(archive_dir)
            self.assertTrue(ver_ok["ok"], ver_ok)
            self.assertEqual(ver_ok["count"], 2)
            self.assertEqual(ver_ok["latest_version"], 2)

            # 5. Tampering with v0001 is detected immediately by verify_archive.
            v1_path = archive_dir / backed[0]["md_file"]
            v1_path.write_text(payload1 + "\ntampered\n", encoding="utf-8")
            ver_bad = hr.verify_archive(archive_dir)
            self.assertFalse(ver_bad["ok"])
            self.assertTrue(any("SHA-256 mismatch" in err for err in ver_bad["errors"]))


class TestNativeIonPoolingAndElasticSync(unittest.TestCase):
    def test_native_cpp_unit_suite(self):
        """Compile and execute a standalone ARM64 C++ unit test for QnnPartition ION slot reuse, ElasticSyncController, and NEON signature scan."""
        from scripts.run_universal_overlay import _discover_compiler, _discover_qnn_include

        cxx = _discover_compiler()
        inc_qnn = _discover_qnn_include()
        if not cxx.is_file() or not (inc_qnn / "QnnInterface.h").is_file():
            self.skipTest("ARM64 clang++ or QAIRT SDK headers unavailable")

        cpp_code = r'''
#include <windows.h>
#include <QnnInterface.h>
#include <QnnMem.h>
#include <arm_neon.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

// Mock minimal IonSharedManager to test QnnPartition liveness ION slot pooling without live NPU context.
namespace qnn_ion_shm {
class IonSharedManager {
public:
    size_t alloc_calls = 0;
    size_t fail_on_alloc_call = 0;
    size_t deregister_calls = 0;
    size_t total_bytes = 0;
    std::vector<Qnn_MemHandle_t> live_handles;
    void* register_tensor(Qnn_Tensor_t& tensor, const uint32_t*, uint32_t, Qnn_DataType_t, size_t byte_size) {
        ++alloc_calls;
        if (fail_on_alloc_call && alloc_calls == fail_on_alloc_call) {
            return nullptr;
        }
        total_bytes += byte_size;
        tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        Qnn_MemHandle_t mh = reinterpret_cast<Qnn_MemHandle_t>(uintptr_t(0x1000u + alloc_calls));
        tensor.v1.memHandle = mh;
        live_handles.push_back(mh);
        return reinterpret_cast<void*>(uintptr_t(0x2000u + alloc_calls));
    }
    void deregister_handle(Qnn_MemHandle_t mh) {
        if (!mh) return;
        ++deregister_calls;
        live_handles.erase(std::remove(live_handles.begin(), live_handles.end(), mh), live_handles.end());
    }
};
} // namespace qnn_ion_shm

#include "qnn_partition.hpp"
#include "partition_abort.hpp"
#include "overlay_extras.hpp"

static Qnn_Tensor_t make_t(const char* name, uint32_t id, uint32_t h, uint32_t w, uint32_t c, Qnn_DataType_t dt) {
    static std::vector<std::array<uint32_t,4>> dim_store;
    dim_store.reserve(128);
    dim_store.push_back({1, h, w, c});
    Qnn_Tensor_t t = QNN_TENSOR_INIT;
    t.version = QNN_TENSOR_VERSION_1;
    t.v1.name = name;
    t.v1.id = id;
    t.v1.dataType = dt;
    t.v1.rank = 4;
    t.v1.dimensions = dim_store.back().data();
    t.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
    t.v1.quantizeParams.scaleOffsetEncoding.scale = 0.01f;
    t.v1.quantizeParams.scaleOffsetEncoding.offset = -128;
    t.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
    t.v1.memHandle = reinterpret_cast<Qnn_MemHandle_t>(uintptr_t(0xBEEFu));
    return t;
}

int main() {
    // Reject malformed B640 descriptors before inspecting the special U8 edge.
    for (int i=0; i<3; ++i) {
        QnnPartition malformed({"part0","part1"}, "partition-b640-exit");
        auto input = make_t("b0_in", 1, 360, 640, 32, QNN_DATATYPE_UFIXED_POINT_16);
        auto edge = make_t("b29_end", 2, 180, 320, 32, QNN_DATATYPE_UFIXED_POINT_8);
        if (i==0) edge.v1.name=nullptr;
        if (i==1) edge.v1.dimensions=nullptr;
        if (i==2) edge.v1.quantizeParams.scaleOffsetEncoding.scale=NAN;
        bool rejected=false;
        try { malformed.inspect("part0",&input,1,&edge,1); }
        catch (const std::runtime_error&) { rejected=true; }
        assert(rejected);
    }
    // 1. Test QnnPartition (dims, dtype) liveness-interval ION slot reuse on a symmetric 5-stage U-Net:
    //    p0: in -> e0 (184x320x64)
    //    p1: e0 -> e1 (92x160x128)
    //    p2: e1 -> e2 (92x160x128)  [e0 is DEAD before p2 runs -> wait: e0 is 184x320x64, e1 is last used AT p2!]
    //    p3: e2 -> e3 (184x320x64)  [e0 was last used at p1 < p3 => e3 REUSES e0's ION handle!]
    //    p4: e3 -> out              [e1 was last used at p2 < p3 => if p3 produced 92x160x128 it would reuse e1!]
    {
        QnnPartition part({"p0", "p1", "p2", "p3", "p4"}, "partition-test-unet");
        auto tin  = make_t("b0_in", 1, 360, 640, 32, QNN_DATATYPE_UFIXED_POINT_16);
        auto e0   = make_t("e0",    2, 184, 320, 64, QNN_DATATYPE_UFIXED_POINT_16);
        auto e1   = make_t("e1",    3,  92, 160,128, QNN_DATATYPE_UFIXED_POINT_16);
        auto e2   = make_t("e2",    4,  92, 160,128, QNN_DATATYPE_UFIXED_POINT_16);
        auto e3   = make_t("e3",    5, 184, 320, 64, QNN_DATATYPE_UFIXED_POINT_16);
        auto tout = make_t("b70_out",6, 360, 640, 4, QNN_DATATYPE_UFIXED_POINT_16);

        Qnn_Tensor_t p0_in[1]={tin}, p0_out[1]={e0};
        Qnn_Tensor_t p1_in[1]={e0},  p1_out[1]={e1};
        Qnn_Tensor_t p2_in[1]={e1},  p2_out[1]={e2};
        Qnn_Tensor_t p3_in[1]={e2},  p3_out[1]={e3};
        Qnn_Tensor_t p4_in[1]={e3},  p4_out[1]={tout};

        part.inspect("p0", p0_in, 1, p0_out, 1);
        part.inspect("p1", p1_in, 1, p1_out, 1);
        part.inspect("p2", p2_in, 1, p2_out, 1);
        part.inspect("p3", p3_in, 1, p3_out, 1);
        part.inspect("p4", p4_in, 1, p4_out, 1);

        qnn_ion_shm::IonSharedManager ion;
        part.bind(ion, tin, tout);
        // e0 (stage 0->1), e1 (stage 1->2), e2 (stage 2->3: cannot reuse e1 because e1 busy_until==2==si),
        // e3 (stage 3->4: CAN reuse e0 because e0 busy_until==1 < 3!).
        assert(part.reused_ion_slots() == 1);
        assert(ion.alloc_calls == 3);
        assert(part.allocated_ion_bytes() < part.logical_edge_bytes());
        assert(part.stage_count() == 5);

        // 1b. Test stage-granular cooperative abort in QnnPartition::execute_abortable.
        static size_t s_exec_calls = 0;
        s_exec_calls = 0;
        QNN_INTERFACE_VER_TYPE mock_api{};
        mock_api.graphExecute = [](Qnn_GraphHandle_t, const Qnn_Tensor_t*, uint32_t,
                                   Qnn_Tensor_t*, uint32_t, Qnn_ProfileHandle_t, Qnn_SignalHandle_t) -> Qnn_ErrorHandle_t {
            ++s_exec_calls;
            return QNN_SUCCESS;
        };
        bool aborted = false;
        size_t ran = 0;
        const auto rc_abort = part.execute_abortable(mock_api, []() { return s_exec_calls >= 2; }, &aborted, &ran);
        assert(rc_abort == QNN_SUCCESS);
        assert(aborted == true);
        assert(ran == 2);
        assert(s_exec_calls == 2);

        s_exec_calls = 0;
        const auto rc_full = part.execute(mock_api);
        assert(rc_full == QNN_SUCCESS);
        assert(s_exec_calls == 5);

        // 1c. Combine QnnPartition::execute_abortable with PartitionAbortGate for Item 1:
        // a cut observed during disp_seq=10 aborts pre-cut seq=10, while post-cut seq=11 runs to completion.
        hexen::PartitionAbortGate gate;
        gate.note_submit(10, 100.0);
        gate.note_submit(11, 116.7);
        gate.observe_alignment(true, 10, 11, false);
        // Repeated rejections on disp_seq=10 must not starve seq=11.
        gate.observe_alignment(true, 10, 12, false);
        assert(gate.cut_valid_from_seq.load() == 11);

        s_exec_calls = 0;
        bool ab10 = false;
        size_t ran10 = 0;
        const auto rc10 = part.execute_abortable(
            mock_api,
            [&]() { return hexen::should_abort_partition_job(true, false, 1, 1, 4, 4, 10, gate); },
            &ab10, &ran10);
        assert(rc10 == QNN_SUCCESS);
        assert(ab10 == true && ran10 == 1);

        s_exec_calls = 0;
        bool ab11 = false;
        size_t ran11 = 0;
        const auto rc11 = part.execute_abortable(
            mock_api,
            [&]() { return hexen::should_abort_partition_job(true, false, 1, 1, 4, 4, 11, gate); },
            &ab11, &ran11);
        assert(rc11 == QNN_SUCCESS);
        assert(ab11 == false && ran11 == 5);

        // 1d. Item 4: Partial ION edge allocation failure must roll back already-registered handles
        // and allow clean fallback to bind_raw() + execute_abortable() with both RAW and MEMHANDLE ext tensors.
        {
            qnn_ion_shm::IonSharedManager fail_ion;
            fail_ion.fail_on_alloc_call = 2; // stage 0 succeeds, stage 1 fails
            QnnPartition pfail({"part0", "part1", "part2"}, "partition-item4");
            auto tin = make_t("b0_in", 1, 180, 320, 32, QNN_DATATYPE_UFIXED_POINT_16);
            auto te0 = make_t("e0",    2, 180, 320, 32, QNN_DATATYPE_UFIXED_POINT_16);
            auto te1 = make_t("e1",    3, 180, 320, 32, QNN_DATATYPE_UFIXED_POINT_16);
            auto tout = make_t("b_out", 4, 180, 320, 32, QNN_DATATYPE_UFIXED_POINT_16);
            pfail.inspect("part0", &tin, 1, &te0, 1);
            pfail.inspect("part1", &te0, 1, &te1, 1);
            pfail.inspect("part2", &te1, 1, &tout, 1);

            bool threw = false;
            try {
                pfail.bind(fail_ion, tin, tout);
            } catch (const std::runtime_error&) {
                threw = true;
            }
            assert(threw);
            assert(fail_ion.alloc_calls == 2);
            assert(fail_ion.deregister_calls == 1);
            assert(fail_ion.live_handles.empty());
            assert(!pfail.is_raw_mode());

            pfail.bind_raw();
            assert(pfail.is_raw_mode());
            assert(pfail.allocated_ion_bytes() > 0);
            assert(fail_ion.live_handles.empty());

            static Qnn_TensorMemType_t s_seen_in_type = QNN_TENSORMEMTYPE_UNDEFINED;
            static Qnn_MemHandle_t s_seen_in_mh = nullptr;
            static void* s_seen_raw_in = nullptr;
            QNN_INTERFACE_VER_TYPE ext_api{};
            ext_api.graphExecute = [](Qnn_GraphHandle_t, const Qnn_Tensor_t* ins, uint32_t,
                                      Qnn_Tensor_t*, uint32_t, Qnn_ProfileHandle_t, Qnn_SignalHandle_t) -> Qnn_ErrorHandle_t {
                if (ins && std::strcmp(ins[0].v1.name, "b0_in") == 0) {
                    s_seen_in_type = ins[0].v1.memType;
                    if (s_seen_in_type == QNN_TENSORMEMTYPE_MEMHANDLE) s_seen_in_mh = ins[0].v1.memHandle;
                    else s_seen_raw_in = ins[0].v1.clientBuf.data;
                }
                return QNN_SUCCESS;
            };
            // Verify external MEMHANDLE preserved in raw_mode_
            assert(pfail.execute_abortable(ext_api, []() { return false; }, nullptr, nullptr, &tin, &tout) == QNN_SUCCESS);
            assert(s_seen_in_type == QNN_TENSORMEMTYPE_MEMHANDLE);
            assert(s_seen_in_mh == tin.v1.memHandle);
            // Verify external RAW preserved in raw_mode_
            uint16_t raw_buf_in[8]{}, raw_buf_out[8]{};
            Qnn_Tensor_t raw_in = tin, raw_out = tout;
            raw_in.v1.memType = QNN_TENSORMEMTYPE_RAW;
            raw_in.v1.clientBuf = {raw_buf_in, sizeof(raw_buf_in)};
            raw_out.v1.memType = QNN_TENSORMEMTYPE_RAW;
            raw_out.v1.clientBuf = {raw_buf_out, sizeof(raw_buf_out)};
            assert(pfail.execute_abortable(ext_api, []() { return false; }, nullptr, nullptr, &raw_in, &raw_out) == QNN_SUCCESS);
            assert(s_seen_in_type == QNN_TENSORMEMTYPE_RAW);
            assert(s_seen_raw_in == raw_buf_in);
        }
    }

    // 2. Test ElasticSyncController budgeting, miss cooldown, and Hot thermal disablement.
    {
        overlay_extras::ElasticSyncController ec;
        double t = 100.0;
        for (int i = 0; i < 6; ++i) { ec.observe_capture(t); t += 16.67; }
        for (int i = 0; i < 3; ++i) ec.observe_work(0, 8.6, 1.2);
        const double w_cool = ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0);
        assert(w_cool >= 9.0 && w_cool <= 12.2);
        // Busy producer, Hot thermal, or active Hz cap must return 0.
        assert(ec.compute_micro_deadline_ms(true, false, overlay_extras::ThermalState::Cool, 0.0) == 0.0);
        assert(ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Hot, 0.0) == 0.0);
        assert(ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 45.0) == 0.0);
        // A single miss engages the hardened 90-frame anti-oscillation cooldown immediately.
        ec.observe_wait_result(false);
        assert(ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0) == 0.0);
        assert(ec.cooldown_frames == 90);
    }

    // 3. Test scan_strided_bgra_signature_neon exact parity vs scalar across odd & 2880x1800 widths.
    for (int cw : {31, 320, 1280}) {
        const int ch = 64, pitch = cw * 4, sx = 8, sy = 8;
        const size_t nx = size_t((cw + sx - 1) / sx), ny = size_t((ch + sy - 1) / sy);
        std::vector<uint8_t> img1(size_t(ch) * pitch), img2(size_t(ch) * pitch);
        for (size_t i = 0; i < img1.size(); ++i) {
            img1[i] = uint8_t((i * 37u + 11u) & 255u);
            img2[i] = img1[i];
        }
        // Perturb a few samples: <=3 (ignored) and >3 (counted).
        img2[(0 * pitch) + (0 * 4) + 1] = uint8_t(int(img1[1]) ^ 2);
        img2[(8 * pitch) + (16 * 4) + 2] = uint8_t((int(img1[(8 * pitch) + (16 * 4) + 2]) + 17) & 255);
        img2[(24 * pitch) + ((cw - 1 - ((cw - 1) % 8)) * 4) + 0] = uint8_t((int(img1[(24 * pitch) + ((cw - 1 - ((cw - 1) % 8)) * 4) + 0]) + 40) & 255);

        std::vector<uint8_t> sig1(nx * ny * 3), sig2(nx * ny * 3);
        size_t chg = 0; int mxd = 0;
        overlay_extras::scan_strided_bgra_signature_neon(img1.data(), pitch, cw, ch, sx, sy, sig1.data(), nullptr, false, chg, mxd);
        overlay_extras::scan_strided_bgra_signature_neon(img2.data(), pitch, cw, ch, sx, sy, sig2.data(), sig1.data(), true, chg, mxd);

        // Scalar oracle
        size_t ref_chg = 0; int ref_max = 0;
        for (size_t i = 0; i < sig1.size(); i += 3) {
            int d0 = std::abs(int(sig2[i]) - int(sig1[i]));
            int d1 = std::abs(int(sig2[i+1]) - int(sig1[i+1]));
            int d2 = std::abs(int(sig2[i+2]) - int(sig1[i+2]));
            int dm = std::max({d0, d1, d2});
            if (dm > ref_max) ref_max = dm;
            if (dm > 3) ++ref_chg;
        }
        assert(chg == ref_chg);
        assert(mxd == ref_max);
    }

    // 4. Test warp_pass1_delta_confidence_neon exact shift & disocclusion zeroing.
    {
        const int gw = 32, gh = 16;
        std::vector<float> ap(gw * gh * 3, 0.5f), ad(gw * gh * 3, 0.25f), cp(gw * gh * 3, 0.5f), out(gw * gh * 3, -1.0f);
        const float conf = overlay_extras::warp_pass1_delta_confidence_neon(ap.data(), ad.data(), cp.data(), out.data(), gw, gh, 2, 1);
        assert(conf > 0.85f && conf < 1.0f);
        // Exposed left border x=0,1 must be zeroed.
        assert(out[0] == 0.0f && out[3] == 0.0f);
        // Interior pixel (y=2, x=4) has full confidence => 0.25f.
        assert(std::fabs(out[(2 * gw + 4) * 3] - 0.25f) < 1e-5f);
    }

    std::printf("NATIVE_CPP_UNIT_PASS\n");
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_native_dragonfly.cpp"
            exe = Path(td) / "test_native_dragonfly.exe"
            src.write_text(cpp_code, encoding="utf-8")
            cmd = [
                str(cxx),
                "-std=c++17",
                "-O2",
                "-static",
                "-DUNICODE",
                "-D_UNICODE",
                "-I", str(ROOT / "native"),
                "-I", str(ROOT / "native" / "third_party"),
                "-I", str(inc_qnn),
                str(src),
                "-o", str(exe),
                "-lgdi32", "-luser32", "-lole32", "-lwindowscodecs", "-lpdh", "-lpsapi",
            ]
            comp = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            self.assertEqual(comp.returncode, 0, f"Compile failed:\n{comp.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stderr}\n{run.stdout}")
            self.assertIn("NATIVE_CPP_UNIT_PASS", run.stdout)

    def test_partition_abort_gate_without_qairt(self):
        """Compile and run QAIRT-free host C++ tests for PartitionAbortGate (CI-safe)."""
        import shutil
        from scripts.run_universal_overlay import _discover_compiler

        # Use the same host toolchain as test_pipeline for this portable test.
        # The hosted x64 Clang can lag the installed Visual Studio STL.
        host = shutil.which("g++")
        cxx = Path(host) if host else _discover_compiler()
        if not cxx.is_file():
            self.skipTest("C++ compiler unavailable")

        cpp_code = r'''
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include "partition_abort.hpp"

int main() {
    hexen::PartitionAbortGate gate;

    // Repeated cut rejections evaluating disp_seq=5 only advance cut_valid_from_seq once (to seq=6),
    // preventing async starvation when A640 post-cut job seq=6 runs across multiple display ticks.
    gate.note_submit(5, 100.0);
    gate.note_submit(6, 116.7);
    gate.observe_alignment(true, 5, 6, false);
    assert(gate.cut_valid_from_seq.load() == 6);
    assert(gate.should_abort_for_cut(5) == true);
    assert(gate.should_abort_for_cut(6) == false);

    // Subsequent display ticks still showing disp_seq=5 pass higher unsubmitted/newer seqs (7, 8),
    // but must NOT move cut_valid_from_seq past 6 and kill post-cut job seq=6.
    gate.observe_alignment(true, 5, 7, false);
    gate.observe_alignment(true, 5, 8, false);
    assert(gate.cut_valid_from_seq.load() == 6);
    assert(gate.should_abort_for_cut(6) == false);

    // Overlap submit-before-align trap: display submits seq=7 BEFORE align() runs on disp_seq=6.
    gate.note_submit(7, 133.3);
    gate.observe_alignment(true, 6, gate.first_post_cut_seq(true, 133.3), false);
    assert(gate.cut_valid_from_seq.load() == 7);
    assert(gate.should_abort_for_cut(6) == true);
    assert(gate.should_abort_for_cut(7) == false);

    // Hybrid early-offer trap: offer already submitted seq=8 with capture_ms=150.0.
    gate.note_submit(8, 150.0);
    assert(gate.first_post_cut_seq(false, 150.0) == 8);
    gate.observe_alignment(true, 7, gate.first_post_cut_seq(false, 150.0), false);
    assert(gate.cut_valid_from_seq.load() == 8);
    assert(gate.should_abort_for_cut(8) == false);

    // Normal accept resets last_cut_disp_seq tracking so a later cut on the same disp_seq rearms if needed.
    gate.observe_alignment(false, 8, 9, false);
    gate.observe_alignment(true, 9, 10, false);
    assert(gate.cut_valid_from_seq.load() == 10);

    gate.reset_cut_tracking();
    assert(gate.cut_valid_from_seq.load() == 0);
    assert(gate.should_abort_for_cut(5) == false);

    // Item 2: Aborted sequence retirement, waiter wakeup, and still-image resubmit state machine.
    {
        hexen::PartitionSeqState seqs;
        std::mutex mu;
        std::condition_variable cv_in, cv_out;
        bool stop = false;
        uint64_t consumed = 0;

        std::thread worker([&]() {
            for (;;) {
                uint64_t my_seq = 0;
                {
                    std::unique_lock<std::mutex> lk(mu);
                    cv_in.wait(lk, [&]() { return stop || seqs.pending_seq != consumed; });
                    if (stop) break;
                    consumed = seqs.pending_seq;
                    my_seq = consumed;
                }
                const bool aborted = (my_seq == 1);
                {
                    std::lock_guard<std::mutex> lk(mu);
                    seqs.on_complete(my_seq, aborted);
                }
                cv_out.notify_all();
            }
        });

        // First submission (seq=1) is aborted: finished_pending_seq MUST retire and wake waiter,
        // published_pending_seq remains 0, can_join_frame is false, and needs_resubmit_after_abort is true.
        {
            std::unique_lock<std::mutex> lk(mu);
            const uint64_t s1 = seqs.on_submit();
            assert(s1 == 1);
            lk.unlock();
            cv_in.notify_one();
            lk.lock();
            cv_out.wait(lk, [&]() { return seqs.finished_pending_seq == s1; });
            assert(seqs.last_finished_aborted == true);
            assert(seqs.published_pending_seq == 0);
            assert(seqs.aborts_total == 1);
            assert(seqs.can_join_frame(1, 1) == false);
            assert(seqs.needs_resubmit_after_abort() == true);
            assert(seqs.has_pending_or_undisplayed(1, 1) == true);
        }

        // Still-image resubmit (seq=2) completes normally and clears last_finished_aborted.
        {
            std::unique_lock<std::mutex> lk(mu);
            const uint64_t s2 = seqs.on_submit();
            assert(s2 == 2);
            lk.unlock();
            cv_in.notify_one();
            lk.lock();
            cv_out.wait(lk, [&]() { return seqs.finished_pending_seq == s2; });
            assert(seqs.last_finished_aborted == false);
            assert(seqs.published_pending_seq == 2);
            assert(seqs.can_join_frame(2, 2) == true);
            assert(seqs.needs_resubmit_after_abort() == false);
        }

        {
            std::lock_guard<std::mutex> lk(mu);
            stop = true;
        }
        cv_in.notify_all();
        worker.join();
    }

    // Item 3: Effect OFF + Lens OPEN with live_preset=1x_640 (4) submitting lens_preset=2x_384_640 (5)
    // must compare against requested_preset (5), never st.live_preset() (4).
    {
        hexen::PartitionAbortGate lens_gate;
        const int live_preset_1x_640 = 4;
        const int lens_preset_2x_384_640 = 5;
        lens_gate.note_requested_preset(lens_preset_2x_384_640);
        lens_gate.note_submit(1, 100.0, lens_preset_2x_384_640);
        const int cmp_preset = lens_gate.current_requested_preset() >= 0
            ? lens_gate.current_requested_preset()
            : live_preset_1x_640;
        assert(cmp_preset == lens_preset_2x_384_640);
        assert(hexen::should_abort_partition_job(
            true, false, 1, 1, cmp_preset, lens_preset_2x_384_640, 1, lens_gate) == false);

        // Changing requested preset to 1x_384 (2) aborts the in-flight 2x_384_640 job.
        lens_gate.note_requested_preset(2);
        assert(hexen::should_abort_partition_job(
            true, false, 1, 1, lens_gate.current_requested_preset(), lens_preset_2x_384_640, 1, lens_gate) == true);
    }

    std::printf("PARTITION_ABORT_GATE_PASS\n");
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_partition_abort_gate.cpp"
            exe = Path(td) / "test_partition_abort_gate.exe"
            src.write_text(cpp_code, encoding="utf-8")
            cmd = [
                str(cxx),
                "-std=c++17",
                "-O2",
                "-static",
                "-I", str(ROOT / "native"),
                str(src),
                "-o", str(exe),
            ]
            comp = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
            self.assertEqual(comp.returncode, 0, f"Compile failed:\n{comp.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stderr}\n{run.stdout}")
            self.assertIn("PARTITION_ABORT_GATE_PASS", run.stdout)

    def test_neon_and_elastic_sync_without_qairt(self):
        """Compile and run ARM64 NEON + ElasticSyncController host C++ tests without QAIRT headers (runs on windows-11-arm CI)."""
        import platform as _plat
        from scripts.run_universal_overlay import _discover_compiler

        if _plat.machine().lower() not in ("arm64", "aarch64"):
            self.skipTest("ARM64 host required for NEON unit test")
        cxx = _discover_compiler()
        if not cxx.is_file():
            self.skipTest("ARM64 clang++ unavailable")

        cpp_code = r'''
#include <windows.h>
#include <arm_neon.h>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "overlay_extras.hpp"

int main() {
    // 1. ElasticSyncController budgeting & miss cooldown
    {
        overlay_extras::ElasticSyncController ec;
        double t = 100.0;
        for (int i = 0; i < 6; ++i) { ec.observe_capture(t); t += 16.67; }
        for (int i = 0; i < 3; ++i) ec.observe_work(0, 8.6, 1.2);
        const double w_cool = ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0);
        assert(w_cool >= 9.0 && w_cool <= 12.2);
        assert(ec.compute_micro_deadline_ms(true, false, overlay_extras::ThermalState::Cool, 0.0) == 0.0);
        assert(ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Hot, 0.0) == 0.0);
        ec.observe_wait_result(false);
        assert(ec.compute_micro_deadline_ms(true, true, overlay_extras::ThermalState::Cool, 0.0) == 0.0);
        assert(ec.cooldown_frames == 90);
    }

    // 2. scan_strided_bgra_signature_neon exact parity vs scalar
    for (int cw : {31, 320, 1280}) {
        const int ch = 64, pitch = cw * 4, sx = 8, sy = 8;
        const size_t nx = size_t((cw + sx - 1) / sx), ny = size_t((ch + sy - 1) / sy);
        std::vector<uint8_t> img1(size_t(ch) * pitch), img2(size_t(ch) * pitch);
        for (size_t i = 0; i < img1.size(); ++i) {
            img1[i] = uint8_t((i * 37u + 11u) & 255u);
            img2[i] = img1[i];
        }
        img2[(0 * pitch) + (0 * 4) + 1] = uint8_t(int(img1[1]) ^ 2);
        img2[(8 * pitch) + (16 * 4) + 2] = uint8_t((int(img1[(8 * pitch) + (16 * 4) + 2]) + 17) & 255);
        img2[(24 * pitch) + ((cw - 1 - ((cw - 1) % 8)) * 4) + 0] =
            uint8_t((int(img1[(24 * pitch) + ((cw - 1 - ((cw - 1) % 8)) * 4) + 0]) + 40) & 255);

        std::vector<uint8_t> sig1(nx * ny * 3), sig2(nx * ny * 3);
        size_t chg = 0; int mxd = 0;
        overlay_extras::scan_strided_bgra_signature_neon(img1.data(), pitch, cw, ch, sx, sy, sig1.data(), nullptr, false, chg, mxd);
        overlay_extras::scan_strided_bgra_signature_neon(img2.data(), pitch, cw, ch, sx, sy, sig2.data(), sig1.data(), true, chg, mxd);

        size_t ref_chg = 0; int ref_max = 0;
        for (size_t i = 0; i < sig1.size(); i += 3) {
            int d0 = std::abs(int(sig2[i]) - int(sig1[i]));
            int d1 = std::abs(int(sig2[i + 1]) - int(sig1[i + 1]));
            int d2 = std::abs(int(sig2[i + 2]) - int(sig1[i + 2]));
            int dm = std::max({d0, d1, d2});
            if (dm > ref_max) ref_max = dm;
            if (dm > 3) ++ref_chg;
        }
        assert(chg == ref_chg);
        assert(mxd == ref_max);
    }

    // 3. warp_pass1_delta_confidence_neon exact shift & disocclusion zeroing
    {
        const int gw = 32, gh = 16;
        std::vector<float> ap(gw * gh * 3, 0.5f), ad(gw * gh * 3, 0.25f), cp(gw * gh * 3, 0.5f), out(gw * gh * 3, -1.0f);
        const float conf = overlay_extras::warp_pass1_delta_confidence_neon(ap.data(), ad.data(), cp.data(), out.data(), gw, gh, 2, 1);
        assert(conf > 0.85f && conf < 1.0f);
        assert(out[0] == 0.0f && out[3] == 0.0f);
        assert(std::fabs(out[(2 * gw + 4) * 3] - 0.25f) < 1e-5f);
    }

    std::printf("NEON_HOST_CPP_PASS\n");
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_neon_ci.cpp"
            exe = Path(td) / "test_neon_ci.exe"
            src.write_text(cpp_code, encoding="utf-8")
            cmd = [
                str(cxx),
                "-std=c++17",
                "-O2",
                "-static",
                "-DUNICODE",
                "-D_UNICODE",
                "-I", str(ROOT / "native"),
                "-I", str(ROOT / "native" / "third_party"),
                str(src),
                "-o", str(exe),
                "-lgdi32", "-luser32", "-lole32", "-lwindowscodecs", "-lpdh", "-lpsapi",
            ]
            comp = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            self.assertEqual(comp.returncode, 0, f"Compile failed:\n{comp.stderr}")
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, f"Run failed:\n{run.stderr}\n{run.stdout}")
            self.assertIn("NEON_HOST_CPP_PASS", run.stdout)


if __name__ == "__main__":
    unittest.main()
