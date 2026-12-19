// Unified Multi-Graph Weight-Sharing Hexagon V81 Compiler / Bencher / Inferencer (opt-in V3.5+).
// Supports:
//   - Single-context multi-graph weight sharing (QNN_HTP_CONTEXT_CONFIG_OPTION_WEIGHT_SHARING_ENABLED)
//     via either QnnTensor_createContextTensor ("context_tensor") or matching graph tensor names ("same_name")
//   - Full HTP V81 compiler/runtime probe knobs (predication, share_io_buffer, assume_same_quant,
//     sparse_weights, vtcm_retention, cached_weights, num_hvx_threads, num_cores, graph_splitting,
//     init_acceleration, extended_udma)
//   - W4 (BW_AXIS_SCALE_OFFSET bitwidth=4 in SFIXED_POINT_8) & W8/W16 per-channel / per-tensor tensors
//   - --compile-multi : compiles N graphs into one shared-weight context/context.bin
//   - --bench-multi [runs] : benchmarks every graph, live graph-switch latency, and chained 2x pairs
//   - --infer-graph <graph_name> <io_dir> : runs real tensors through any named graph for live PSNR audit

#define main retained_encoder_entry_not_called
#include "quant_ffn.cpp"
#undef main

#include "json.hpp"
using Json = nlohmann::json;

#include "System/QnnSystemInterface.h"
#include "HTP/QnnHtpContext.h"
#include "HTP/QnnHtpDevice.h"
#include "HTP/QnnHtpGraph.h"
#include "HTP/QnnHtpPerfInfrastructure.h"
#include "HTP/QnnHtpSystemContext.h"
#include "qnn_ion_shm.hpp"
#include "qnn_partition.hpp"
#include "qnn_dep_check.hpp"

#include <bcrypt.h>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <deque>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

Json readjson(const fs::path& p) {
    std::ifstream f(p);
    if (!f) throw std::runtime_error("missing JSON " + p.string());
    Json j;
    f >> j;
    return j;
}

void savejson(const fs::path& p, const Json& j) {
    std::ofstream f(p);
    f << j.dump(2) << "\n";
    if (!f) throw std::runtime_error("write JSON " + p.string());
}

std::string hashbytes(const std::vector<uint8_t>& b) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        throw std::runtime_error("SHA alg");
    DWORD n = 0, sz = 0;
    BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&n, sizeof(n), &sz, 0);
    std::vector<uint8_t> obj(n), digest(32);
    if (BCryptCreateHash(alg, &h, obj.data(), n, nullptr, 0, 0) < 0 ||
        BCryptHashData(h, (PUCHAR)b.data(), (ULONG)b.size(), 0) < 0 ||
        BCryptFinishHash(h, digest.data(), 32, 0) < 0) {
        if (h) BCryptDestroyHash(h);
        BCryptCloseAlgorithmProvider(alg, 0);
        throw std::runtime_error("SHA256");
    }
    BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    std::ostringstream s;
    for (auto v : digest) s << std::hex << std::setw(2) << std::setfill('0') << int(v);
    return s.str();
}

struct UnifiedRuntime {
    QNN_INTERFACE_VER_TYPE api{};
    QNN_SYSTEM_INTERFACE_VER_TYPE sys{};
    Qnn_BackendHandle_t backend = nullptr;

    explicit UnifiedRuntime(const fs::path& sdk) {
        auto dll = qnn_dep_check::load_runtime(sdk, L"QnnHtp.dll");
        if (!dll) throw std::runtime_error("load QnnHtp.dll from " + sdk.string());
        auto get = reinterpret_cast<decltype(&QnnInterface_getProviders)>(GetProcAddress(dll, "QnnInterface_getProviders"));
        const QnnInterface_t** p = nullptr;
        uint32_t n = 0;
        qcheck(get(&p, &n), "providers");
        bool found = false;
        for (uint32_t i = 0; i < n; ++i) {
            if (p[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
                p[i]->apiVersion.coreApiVersion.minor >= QNN_API_VERSION_MINOR) {
                api = p[i]->QNN_INTERFACE_VER_NAME;
                found = true;
                break;
            }
        }
        if (!found) throw std::runtime_error("core API mismatch");
        qcheck(api.backendCreate(nullptr, nullptr, &backend), "backendCreate");

        auto sdll = qnn_dep_check::load_runtime(sdk, L"QnnSystem.dll");
        if (!sdll) throw std::runtime_error("load QnnSystem.dll");
        auto sg = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(GetProcAddress(sdll, "QnnSystemInterface_getProviders"));
        const QnnSystemInterface_t** sp = nullptr;
        qcheck(sg(&sp, &n), "system providers");
        found = false;
        for (uint32_t i = 0; i < n; ++i) {
            if (sp[i]->systemApiVersion.major == QNN_SYSTEM_API_VERSION_MAJOR &&
                sp[i]->systemApiVersion.minor >= QNN_SYSTEM_API_VERSION_MINOR) {
                sys = sp[i]->QNN_SYSTEM_INTERFACE_VER_NAME;
                found = true;
                break;
            }
        }
        if (!found) throw std::runtime_error("system API mismatch");
        qnn_dep_check::audit_runtime_once(sdk / "QnnHtp.dll", true);
    }

    ~UnifiedRuntime() {
        if (backend) api.backendFree(backend);
    }
};

struct PerfGuard {
    QnnHtpDevice_PerfInfrastructure_t perf{};
    uint32_t id = 0;
    bool active = false;
    Qnn_ErrorHandle_t set_status = QNN_SUCCESS;
    Qnn_ErrorHandle_t rpc_status = QNN_SUCCESS;
    Qnn_ErrorHandle_t dcvs_status = QNN_SUCCESS;
    Qnn_ErrorHandle_t hmx_timeout_status = QNN_SUCCESS;
    bool rpc_submitted = false;
    bool dcvs_submitted = false;
    bool hmx_timeout_submitted = false;

    PerfGuard(UnifiedRuntime& rt, const Json& opts) {
        const uint32_t poll_us = opts.value("rpc_polling_us", 1000u);
        const bool burst = opts.value("dcvs_burst", true);
        const uint32_t hmx_timeout_us = opts.value("hmx_timeout_us", 30000u);
        if (poll_us == 0 && !burst && hmx_timeout_us == 0) return;
        QnnDevice_Infrastructure_t raw = nullptr;
        if (rt.api.deviceGetInfrastructure(&raw) != QNN_SUCCESS || !raw) return;
        auto* p = reinterpret_cast<QnnHtpDevice_Infrastructure_t*>(raw);
        if (p->infraType != QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) return;
        perf = p->perfInfra;
        if (perf.createPowerConfigId(0, 0, &id) != QNN_SUCCESS) return;
        active = true;
        auto submit_one = [&](const QnnHtpPerfInfrastructure_PowerConfig_t& cfg) -> Qnn_ErrorHandle_t {
            const QnnHtpPerfInfrastructure_PowerConfig_t* ptrs[2] = {&cfg, nullptr};
            return perf.setPowerConfig(id, ptrs);
        };
        if (poll_us > 0) {
            QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
            c.rpcPollingTimeConfig = poll_us;
            rpc_submitted = true;
            rpc_status = submit_one(c);
            if (rpc_status != QNN_SUCCESS && set_status == QNN_SUCCESS) set_status = rpc_status;
        }
        if (burst) {
            QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
            c.dcvsV3Config.contextId = id;
            c.dcvsV3Config.setDcvsEnable = 1;
            c.dcvsV3Config.dcvsEnable = 0;
            c.dcvsV3Config.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
            c.dcvsV3Config.setSleepLatency = 1;
            c.dcvsV3Config.sleepLatency = opts.value("sleep_latency_us", 10u);
            c.dcvsV3Config.setSleepDisable = 1;
            c.dcvsV3Config.sleepDisable = 1;
            c.dcvsV3Config.setBusParams = 1;
            c.dcvsV3Config.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            c.dcvsV3Config.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            c.dcvsV3Config.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            c.dcvsV3Config.setCoreParams = 1;
            c.dcvsV3Config.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            c.dcvsV3Config.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            c.dcvsV3Config.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
            dcvs_submitted = true;
            dcvs_status = submit_one(c);
            if (dcvs_status != QNN_SUCCESS && set_status == QNN_SUCCESS) set_status = dcvs_status;
        }
        // NOTE: QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US is an enum (not a macro),
        // so never guard it with #ifdef. Submit individually so unsupported firmware cannot poison RPC/DCVS.
        if (hmx_timeout_us > 0) {
            QnnHtpPerfInfrastructure_PowerConfig_t c = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
            c.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_HMX_TIMEOUT_INTERVAL_US;
            c.hmxTimeoutIntervalUsConfig = hmx_timeout_us;
            hmx_timeout_submitted = true;
            hmx_timeout_status = submit_one(c);
        }
    }

    ~PerfGuard() {
        if (active && id) perf.destroyPowerConfigId(id);
    }
};

struct TensorPack {
    std::deque<std::vector<Qnn_ScaleOffset_t>> axis_so_storage;
    std::deque<std::vector<float>> bw_scales_storage;
    std::deque<std::vector<int32_t>> bw_offsets_storage;
    std::vector<std::unique_ptr<QT>> ts;
    std::vector<QT*> it, ot;
    std::vector<std::vector<uint8_t>> ib, ob;

    void load(const fs::path& folder, bool load_static_bytes, const fs::path& static_override_dir = {}) {
        Json axis_scales = Json::object();
        if (fs::exists(folder / "axis_scales.json")) {
            axis_scales = readjson(folder / "axis_scales.json");
        }
        std::ifstream f(folder / "tensors.txt");
        if (!f) throw std::runtime_error("missing tensors.txt in " + folder.string());
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty()) continue;
            auto v = std::make_unique<QT>();
            uint32_t rank = 0;
            std::istringstream s(line);
            s >> v->name >> v->role >> v->bits >> v->sign >> v->scale >> v->zp >> rank;
            v->dims.resize(rank);
            for (auto& d : v->dims) s >> d;
            s >> v->file;
            if (!s) throw std::runtime_error("bad tensor line: " + line);
            auto& t = v->t.v1;
            t.name = v->name.c_str();
            t.type = v->role == 1 ? QNN_TENSOR_TYPE_APP_WRITE :
                     v->role == 2 ? QNN_TENSOR_TYPE_APP_READ :
                     v->role == 3 ? QNN_TENSOR_TYPE_STATIC : QNN_TENSOR_TYPE_NATIVE;
            if (v->bits == 32) t.dataType = QNN_DATATYPE_SFIXED_POINT_32;
            else if (v->bits == 16) t.dataType = v->sign ? QNN_DATATYPE_SFIXED_POINT_16 : QNN_DATATYPE_UFIXED_POINT_16;
            else t.dataType = v->sign ? QNN_DATATYPE_SFIXED_POINT_8 : QNN_DATATYPE_UFIXED_POINT_8;

            t.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
            if (axis_scales.contains(v->name)) {
                const auto& as = axis_scales[v->name];
                const auto& scs = as.at("scales");
                const auto& offs = as.at("offsets");
                const uint32_t bw = as.value("bitwidth", uint32_t(v->bits));
                if (bw == 4) {
                    std::vector<float> fscs(scs.size());
                    std::vector<int32_t> ioffs(offs.size());
                    for (size_t k = 0; k < scs.size(); ++k) {
                        fscs[k] = scs[k].get<float>();
                        ioffs[k] = -offs[k].get<int32_t>();
                    }
                    bw_scales_storage.push_back(std::move(fscs));
                    bw_offsets_storage.push_back(std::move(ioffs));
                    t.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_BW_AXIS_SCALE_OFFSET;
                    t.quantizeParams.bwAxisScaleOffsetEncoding.bitwidth = 4;
                    t.quantizeParams.bwAxisScaleOffsetEncoding.axis = as.at("axis").get<int32_t>();
                    t.quantizeParams.bwAxisScaleOffsetEncoding.numElements = uint32_t(bw_scales_storage.back().size());
                    t.quantizeParams.bwAxisScaleOffsetEncoding.scales = bw_scales_storage.back().data();
                    t.quantizeParams.bwAxisScaleOffsetEncoding.offsets = bw_offsets_storage.back().data();
                } else {
                    std::vector<Qnn_ScaleOffset_t> so(scs.size());
                    for (size_t k = 0; k < scs.size(); ++k) {
                        so[k].scale = scs[k].get<float>();
                        so[k].offset = -offs[k].get<int32_t>();
                    }
                    axis_so_storage.push_back(std::move(so));
                    t.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_AXIS_SCALE_OFFSET;
                    t.quantizeParams.axisScaleOffsetEncoding.axis = as.at("axis").get<int32_t>();
                    t.quantizeParams.axisScaleOffsetEncoding.numScaleOffsets = uint32_t(axis_so_storage.back().size());
                    t.quantizeParams.axisScaleOffsetEncoding.scaleOffset = axis_so_storage.back().data();
                }
            } else {
                t.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
                t.quantizeParams.scaleOffsetEncoding = {v->scale, -v->zp};
            }
            t.rank = rank;
            t.dimensions = v->dims.data();
            t.memType = QNN_TENSORMEMTYPE_RAW;
            size_t count = 1;
            for (auto d : v->dims) count *= d;
            const uint32_t store_bits = (v->bits == 4) ? 8u : v->bits;
            if (v->role == 1) {
                it.push_back(v.get());
                ib.emplace_back(count * store_bits / 8, 0);
            } else if (v->role == 2) {
                ot.push_back(v.get());
                ob.emplace_back(count * store_bits / 8, 0);
            } else if (v->role == 3 && load_static_bytes) {
                fs::path fpath = folder / v->file;
                if (!fs::exists(fpath) && !static_override_dir.empty()) {
                    fpath = static_override_dir / v->file;
                }
                v->data = readbytes(fpath);
                t.clientBuf = {v->data.data(), uint32_t(v->data.size())};
            }
            ts.push_back(std::move(v));
        }
    }
};

struct GraphBinInfo {
    std::string name;
    Json htp = Json::object();
    std::unordered_map<std::string, uint32_t> in_ids;
    std::unordered_map<std::string, uint32_t> out_ids;
};

std::vector<GraphBinInfo> inspectAllGraphs(UnifiedRuntime& rt,
                                           const std::vector<uint8_t>& bin,
                                           const std::vector<QnnPartition*>& partitions = {}) {
    QnnSystemContext_Handle_t h = nullptr;
    qcheck(rt.sys.systemContextCreate(&h), "systemContextCreate");
    const QnnSystemContext_BinaryInfo_t* info = nullptr;
    Qnn_ContextBinarySize_t sz = 0;
    qcheck(rt.sys.systemContextGetBinaryInfo(h, (void*)bin.data(), bin.size(), &info, &sz), "getBinaryInfo");

    uint32_t ng = 0;
    QnnSystemContext_GraphInfo_t* gs = nullptr;
    if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3) {
        ng = info->contextBinaryInfoV3.numGraphs;
        gs = info->contextBinaryInfoV3.graphs;
    } else if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) {
        ng = info->contextBinaryInfoV2.numGraphs;
        gs = info->contextBinaryInfoV2.graphs;
    } else {
        ng = info->contextBinaryInfoV1.numGraphs;
        gs = info->contextBinaryInfoV1.graphs;
    }

    auto collect_ids = [](Qnn_Tensor_t* arr, uint32_t cnt, std::unordered_map<std::string, uint32_t>& dst) {
        for (uint32_t i = 0; i < cnt; ++i) {
            const char* nm = arr[i].version == QNN_TENSOR_VERSION_1 ? arr[i].v1.name : arr[i].v2.name;
            uint32_t tid = arr[i].version == QNN_TENSOR_VERSION_1 ? arr[i].v1.id : arr[i].v2.id;
            if (nm) dst[nm] = tid;
        }
    };

    std::vector<GraphBinInfo> out;
    out.reserve(ng);
    for (uint32_t gi = 0; gi < ng; ++gi) {
        GraphBinInfo bi;
        auto& g = gs[gi];
        if (g.version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) {
            auto& v = g.graphInfoV3;
            bi.name = v.graphName ? v.graphName : "";
            collect_ids(v.graphInputs, v.numGraphInputs, bi.in_ids);
            collect_ids(v.graphOutputs, v.numGraphOutputs, bi.out_ids);
            for (auto* part : partitions) {
                part->inspect(v.graphName, v.graphInputs, v.numGraphInputs, v.graphOutputs, v.numGraphOutputs);
            }
            if (v.graphBlobInfo && v.graphBlobInfoSize >= sizeof(QnnHtpSystemContext_GraphBlobInfo_t)) {
                uint32_t ver = 0;
                memcpy(&ver, v.graphBlobInfo, 4);
                if (ver == QNN_SYSTEM_CONTEXT_HTP_GRAPH_INFO_BLOB_VERSION_V1) {
                    QnnHtpSystemContext_GraphBlobInfo_t blob{};
                    memcpy(&blob, v.graphBlobInfo, sizeof(blob));
                    auto& hb = blob.contextBinaryGraphBlobInfoV1;
                    bi.htp = {
                        {"vtcm_MB", hb.vtcmSize},
                        {"spill_fill_buffer_bytes", hb.spillFillBufferSize},
                        {"optimization_level", hb.optimizationLevel},
                        {"hvx_threads", hb.numHvxThreads},
                        {"dlbc", hb.htpDlbc},
                    };
                }
            }
        } else if (g.version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) {
            auto& v = g.graphInfoV2;
            bi.name = v.graphName ? v.graphName : "";
            collect_ids(v.graphInputs, v.numGraphInputs, bi.in_ids);
            collect_ids(v.graphOutputs, v.numGraphOutputs, bi.out_ids);
            for (auto* part : partitions) {
                part->inspect(v.graphName, v.graphInputs, v.numGraphInputs, v.graphOutputs, v.numGraphOutputs);
            }
        } else {
            auto& v = g.graphInfoV1;
            bi.name = v.graphName ? v.graphName : "";
            collect_ids(v.graphInputs, v.numGraphInputs, bi.in_ids);
            collect_ids(v.graphOutputs, v.numGraphOutputs, bi.out_ids);
            for (auto* part : partitions) {
                part->inspect(v.graphName, v.graphInputs, v.numGraphInputs, v.graphOutputs, v.numGraphOutputs);
            }
        }
        out.push_back(std::move(bi));
    }
    rt.sys.systemContextFree(h);
    return out;
}

void build_graph_configs(const Json& opts,
                         std::deque<QnnHtpGraph_CustomConfig_t>& htp_cfgs,
                         std::deque<QnnGraph_Config_t>& g_cfgs,
                         std::vector<const QnnGraph_Config_t*>& ptrs) {
    auto add_custom = [&](const QnnHtpGraph_CustomConfig_t& hc) {
        htp_cfgs.push_back(hc);
        QnnGraph_Config_t gc = QNN_GRAPH_CONFIG_INIT;
        gc.option = QNN_GRAPH_CONFIG_OPTION_CUSTOM;
        gc.customConfig = &htp_cfgs.back();
        g_cfgs.push_back(gc);
    };
    {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_VTCM_SIZE_IN_MB;
        hc.vtcmSizeInMB = opts.value("vtcm_mb", 8u);
        add_custom(hc);
    }
    {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
        hc.optimizationOption.type = QNN_HTP_GRAPH_OPTIMIZATION_TYPE_FINALIZE_OPTIMIZATION_FLAG;
        hc.optimizationOption.floatValue = opts.value("opt_level", 3.0f);
        add_custom(hc);
    }
    if (opts.value("num_hvx_threads", 0u) > 0u) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_NUM_HVX_THREADS;
        hc.numHvxThreads = opts.value("num_hvx_threads", 8u);
        add_custom(hc);
    }
    if (opts.value("num_cores", 0u) > 0u) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_NUM_CORES;
        hc.numCores = opts.value("num_cores", 1u);
        add_custom(hc);
    }
    if (opts.value("enable_predication", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_ENABLE_PREDICATION;
        hc.enablePredication = true;
        add_custom(hc);
    }
    if (opts.value("share_io_buffer", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_SHARE_IO_BUFFER;
        hc.shareIOBuffer = true;
        add_custom(hc);
    }
    if (opts.value("assume_same_quant", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_ASSUME_SAME_QUANT;
        hc.assumeSameQuant = true;
        add_custom(hc);
    }
    if (opts.value("sparse_weights", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
        hc.optimizationOption.type = QNN_HTP_GRAPH_OPTIMIZATION_TYPE_ENABLE_SPARSE_WEIGHTS_COMPRESSION;
        hc.optimizationOption.floatValue = 1.0f;
        add_custom(hc);
    }
    if (opts.value("vtcm_retention", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
        hc.optimizationOption.type = QNN_HTP_GRAPH_OPTIMIZATION_TYPE_ENABLE_VTCM_RETENTION;
        hc.optimizationOption.floatValue = 1.0f;
        add_custom(hc);
    }
    if (opts.value("cached_weights", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
        hc.optimizationOption.type = QNN_HTP_GRAPH_OPTIMIZATION_TYPE_ENABLE_CACHED_WEIGHTS;
        hc.optimizationOption.floatValue = 1.0f;
        add_custom(hc);
    }
    if (opts.value("dlbc", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_OPTIMIZATION;
        hc.optimizationOption.type = QNN_HTP_GRAPH_OPTIMIZATION_TYPE_ENABLE_DLBC;
        hc.optimizationOption.floatValue = 1.0f;
        add_custom(hc);
    }
    if (opts.value("short_depth_conv_off", false)) {
        QnnHtpGraph_CustomConfig_t hc = QNN_HTP_GRAPH_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_GRAPH_CONFIG_OPTION_SHORT_DEPTH_CONV_ON_HMX_OFF;
        hc.shortDepthConvOnHmxOff = true;
        add_custom(hc);
    }
    for (auto& g : g_cfgs) ptrs.push_back(&g);
    ptrs.push_back(nullptr);
}

void build_context_configs(const Json& copts, bool is_deserialize,
                           std::deque<QnnHtpContext_CustomConfig_t>& htp_cfgs,
                           std::deque<QnnContext_Config_t>& c_cfgs,
                           std::vector<const QnnContext_Config_t*>& ptrs) {
    auto add_custom = [&](const QnnHtpContext_CustomConfig_t& hc) {
        htp_cfgs.push_back(hc);
        QnnContext_Config_t cc = QNN_CONTEXT_CONFIG_INIT;
        cc.option = QNN_CONTEXT_CONFIG_OPTION_CUSTOM;
        cc.customConfig = &htp_cfgs.back();
        c_cfgs.push_back(cc);
    };
    if (!is_deserialize && copts.value("weight_sharing", false)) {
        QnnHtpContext_CustomConfig_t hc = QNN_HTP_CONTEXT_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_CONTEXT_CONFIG_OPTION_WEIGHT_SHARING_ENABLED;
        hc.weightSharingEnabled = true;
        add_custom(hc);
    }
    if (!is_deserialize && copts.value("prepare_only", false)) {
        QnnHtpContext_CustomConfig_t hc = QNN_HTP_CONTEXT_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_CONTEXT_CONFIG_OPTION_PREPARE_ONLY;
        hc.isPrepareOnly = true;
        add_custom(hc);
    }
    if (!is_deserialize && copts.value("graph_splitting", false)) {
        QnnHtpContext_CustomConfig_t hc = QNN_HTP_CONTEXT_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_CONTEXT_CONFIG_OPTION_GRAPH_SPLITTING_CONFIGS;
        hc.graphSplittingConfigs.graphSplittingEnabled = true;
        add_custom(hc);
    }
    if (!is_deserialize && copts.value("use_extended_udma", false)) {
        QnnHtpContext_CustomConfig_t hc = QNN_HTP_CONTEXT_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_CONTEXT_CONFIG_OPTION_USE_EXTENDED_UDMA;
        hc.useExtendedUdma = true;
        add_custom(hc);
    }
    if (is_deserialize && copts.value("init_acceleration", false)) {
        QnnHtpContext_CustomConfig_t hc = QNN_HTP_CONTEXT_CUSTOM_CONFIG_INIT;
        hc.option = QNN_HTP_CONTEXT_CONFIG_OPTION_INIT_ACCELERATION;
        hc.initAcceleration = true;
        add_custom(hc);
    }
    for (auto& c : c_cfgs) ptrs.push_back(&c);
    ptrs.push_back(nullptr);
}

Json stats_from_vec(std::vector<double> times) {
    if (times.empty()) return Json::object();
    std::vector<double> s = times;
    std::sort(s.begin(), s.end());
    double sum = 0.0;
    for (double v : times) sum += v;
    const double med = s[s.size() / 2];
    const double p95 = s[std::min(s.size() - 1, size_t(std::floor(double(s.size() - 1) * 0.95)))];
    return Json{
        {"median", med},
        {"p95", p95},
        {"mean", sum / double(times.size())},
        {"min", s.front()},
        {"max", s.back()},
    };
}

} // namespace

#ifdef HEXEN_FLOW_LAB
// In-process research entry point. The callback may execute named graphs
// synchronously only during this call. All buffers stay owned by this session.
using FlowInvoke = double(*)(void*,const char*,void**,const size_t*,size_t);
using FlowTrial = int(*)(void*,FlowInvoke);
#include "flow_lab.hpp"
#include "neuflow_trial.hpp"
extern "C" __declspec(dllexport) int flow_trial(const wchar_t* dir, FlowTrial trial) {
    const wchar_t* argv[]={L"flow_lab",dir,L"--bench-multi"};
    const int argc=3;
#else
int wmain(int argc, wchar_t** argv) {
#endif
    try {
        if (argc < 3) {
            std::cerr << "Usage:\n"
                      << "  teacher_v35_unified_bench.exe <dir> --compile-multi\n"
                      << "  teacher_v35_unified_bench.exe <dir> --bench-multi [runs]\n"
                      << "  teacher_v35_unified_bench.exe <dir> --infer-graph <graph_name> <io_dir>\n";
            return 1;
        }
        const fs::path home = argv[1];
        const std::wstring mode = argv[2];
        const bool do_compile = (mode == L"--compile-multi");
        const bool do_bench = (mode == L"--bench-multi");
        const bool do_infer = (mode == L"--infer-graph");
        const bool do_infer_all = (mode == L"--infer-all");
        if (!do_compile && !do_bench && !do_infer && !do_infer_all) {
            throw std::runtime_error("unknown mode");
        }

        const Json cfg = readjson(home / "session.json");
        const Json copts = cfg.value("context_options", Json::object());
        const Json gopts_default = cfg.value("graph_options", Json::object());
        const fs::path cache_dir = home / "context";
        const std::string share_mode = cfg.value("share_mode", std::string("same_name"));
        const fs::path shared_dir = cfg.contains("shared_weights") ? fs::path(cfg.at("shared_weights").get<std::string>()) : fs::path();
        const Json graphs_cfg = cfg.at("graphs");

        const fs::path sdk_dir = qnn_dep_check::resolve_qnn_sdk_dir();
        UnifiedRuntime rt(sdk_dir);

        auto resolve_graph_folder = [&](const std::string& gname, const std::string& raw_g) -> fs::path {
            fs::path p(raw_g);
            if (fs::exists(p / "tensors.txt")) return p;
            if (fs::exists(home / p / "tensors.txt")) return home / p;
            if (fs::exists(home / "graphs" / gname / "tensors.txt")) return home / "graphs" / gname;
            return p;
        };

        if (do_compile) {
            std::deque<QnnHtpContext_CustomConfig_t> c_htp;
            std::deque<QnnContext_Config_t> c_cfgs;
            std::vector<const QnnContext_Config_t*> c_ptrs;
            build_context_configs(copts, false, c_htp, c_cfgs, c_ptrs);

            uint32_t offline_arch = copts.value("offline_htp_arch", 0u);
            if (offline_arch == 0u && copts.value("offline_v81_device", false)) {
                offline_arch = uint32_t(QNN_HTP_DEVICE_ARCH_V81);
            }
            const auto live_caps = (offline_arch == 0u) ? qnn_dep_check::query_htp_platform_caps(rt.api)
                                                        : qnn_dep_check::HtpPlatformCaps{};
            const uint32_t ds_arch = qnn_dep_check::detect_driverstore_htp_arch();
            const uint32_t effective_arch = offline_arch ? offline_arch
                : (live_caps.queried && live_caps.arch > 0 ? live_caps.arch : ds_arch);
            if (offline_arch > 0u) {
                std::cout << "[htp-compile] Offline target Hexagon arch=V" << offline_arch << "\n" << std::flush;
            } else if (live_caps.queried) {
                std::cout << "[htp-compile] Live Hexagon arch=V" << live_caps.arch
                          << " vtcm=" << live_caps.vtcm_mb << "MB dlbc=" << (live_caps.dlbc_support ? 1 : 0)
                          << " soc=" << live_caps.soc_model << "\n" << std::flush;
            }

            Qnn_DeviceHandle_t device = nullptr;
            if (offline_arch > 0u) {
                QnnHtpDevice_CustomConfig_t dc = {};
                dc.option = QNN_HTP_DEVICE_CONFIG_OPTION_ARCH;
                dc.arch.deviceId = 0;
                dc.arch.arch = static_cast<QnnHtpDevice_Arch_t>(offline_arch);
                QnnDevice_Config_t dcfg = QNN_DEVICE_CONFIG_INIT;
                dcfg.option = QNN_DEVICE_CONFIG_OPTION_CUSTOM;
                dcfg.customConfig = &dc;
                const QnnDevice_Config_t* dptrs[2] = {&dcfg, nullptr};
                if (rt.api.deviceCreate) {
                    const std::string tag = "deviceCreate(offline_v" + std::to_string(offline_arch) + ")";
                    qcheck(rt.api.deviceCreate(nullptr, dptrs, &device), tag.c_str());
                }
            }
            Qnn_ContextHandle_t context = nullptr;
            qcheck(rt.api.contextCreate(rt.backend, device, c_ptrs.size() > 1 ? c_ptrs.data() : nullptr, &context),
                   "contextCreate");

            // Optional context-scoped shared static tensors (for share_mode == "context_tensor")
            TensorPack shared_pack;
            std::unordered_map<std::string, Qnn_Tensor_t> shared_map;
            if (share_mode == "context_tensor" && !shared_dir.empty() && fs::exists(shared_dir / "tensors.txt")) {
                shared_pack.load(shared_dir, true);
                for (auto& v : shared_pack.ts) {
                    qcheck(rt.api.tensorCreateContextTensor(context, &v->t), ("ctx_tensor:" + v->name).c_str());
                    shared_map[v->name] = v->t;
                }
                std::cout << "Registered " << shared_map.size() << " shared context static tensors\n" << std::flush;
            }

            Json per_graph_compile = Json::array();
            const double t_all0 = now_ms();
            for (const auto& gitem : graphs_cfg) {
                const std::string gname = gitem.at("name").get<std::string>();
                const fs::path folder = resolve_graph_folder(gname, gitem.at("graph").get<std::string>());
                Json opts = gopts_default;
                if (gitem.contains("graph_options")) {
                    for (auto& [k, v] : gitem["graph_options"].items()) opts[k] = v;
                }
                // Auto-adapt V79+/V81-only features on V73 / lower-VTCM Snapdragon X1 SKUs.
                if (opts.value("dlbc", false) &&
                    ((effective_arch > 0u && effective_arch < 79u) || (live_caps.queried && !live_caps.dlbc_support))) {
                    std::cout << "  [htp-caps] Disabling DLBC on Hexagon V" << effective_arch << " for '" << gname << "'\n" << std::flush;
                    opts["dlbc"] = false;
                }
                if (live_caps.queried && live_caps.vtcm_mb > 0u && opts.value("vtcm_mb", 8u) > live_caps.vtcm_mb) {
                    std::cout << "  [htp-caps] Clamping vtcm_mb " << opts.value("vtcm_mb", 8u)
                              << " -> " << live_caps.vtcm_mb << " MB for '" << gname << "'\n" << std::flush;
                    opts["vtcm_mb"] = live_caps.vtcm_mb;
                }

                TensorPack pack;
                pack.load(folder, true, shared_dir);

                std::deque<QnnHtpGraph_CustomConfig_t> htp_cfgs;
                std::deque<QnnGraph_Config_t> g_cfgs;
                std::vector<const QnnGraph_Config_t*> g_ptrs;
                build_graph_configs(opts, htp_cfgs, g_cfgs, g_ptrs);

                Qnn_GraphHandle_t graph = nullptr;
                const double t0 = now_ms();
                Qnn_ErrorHandle_t gc_rc = rt.api.graphCreate(context, gname.c_str(), g_ptrs.data(), &graph);
                if (gc_rc != QNN_SUCCESS && opts.value("dlbc", false)) {
                    std::cerr << "  [htp-fallback] graphCreate(" << gname << ") returned " << gc_rc
                              << " with dlbc=true; retrying with dlbc=false...\n";
                    opts["dlbc"] = false;
                    htp_cfgs.clear(); g_cfgs.clear(); g_ptrs.clear();
                    build_graph_configs(opts, htp_cfgs, g_cfgs, g_ptrs);
                    gc_rc = rt.api.graphCreate(context, gname.c_str(), g_ptrs.data(), &graph);
                }
                if (gc_rc != QNN_SUCCESS && opts.value("vtcm_mb", 8u) > 4u) {
                    std::cerr << "  [htp-fallback] graphCreate(" << gname << ") returned " << gc_rc
                              << " with vtcm_mb=" << opts.value("vtcm_mb", 8u) << "; retrying with vtcm_mb=4...\n";
                    opts["vtcm_mb"] = 4u;
                    htp_cfgs.clear(); g_cfgs.clear(); g_ptrs.clear();
                    build_graph_configs(opts, htp_cfgs, g_cfgs, g_ptrs);
                    gc_rc = rt.api.graphCreate(context, gname.c_str(), g_ptrs.data(), &graph);
                }
                qcheck(gc_rc, ("graphCreate:" + gname).c_str());

                std::vector<Qnn_Tensor_t> resolved(pack.ts.size());
                for (size_t i = 0; i < pack.ts.size(); ++i) {
                    auto& v = pack.ts[i];
                    if (v->role == 3 && !shared_map.empty()) {
                        auto it_s = shared_map.find(v->name);
                        if (it_s != shared_map.end()) {
                            resolved[i] = it_s->second;
                            continue;
                        }
                    }
                    qcheck(rt.api.tensorCreateGraphTensor(graph, &v->t), (gname + ":" + v->name).c_str());
                    resolved[i] = v->t;
                }

                const bool validate_ops = opts.value("validate_ops", false);
                std::unordered_map<std::string, Qnn_Tensor_t> param_tensor_cache;
                size_t param_seq = 0;

                Json nodes = readjson(folder / "graph.json");
                for (auto& node : nodes) {
                    std::string name = node["name"], type = node["type"];
                    std::vector<Qnn_Tensor_t> ins, outs;
                    for (int id : node["inputs"]) ins.push_back(resolved.at(size_t(id)));
                    for (int id : node["outputs"]) outs.push_back(resolved.at(size_t(id)));
                    std::vector<Qnn_Param_t> params;
                    std::deque<std::vector<uint32_t>> dims;
                    std::deque<std::vector<int32_t>> vals;
                    std::deque<std::string> pnames;
                    for (auto& pj : node["params"]) {
                        Qnn_Param_t p = QNN_PARAM_INIT;
                        p.name = pj["name"].get_ref<const std::string&>().c_str();
                        std::string kind = pj["kind"];
                        if (kind == "tensor_i32" || kind == "tensor_u32") {
                            p.paramType = QNN_PARAMTYPE_TENSOR;
                            auto dvec = pj["shape"].get<std::vector<uint32_t>>();
                            auto vvec = pj["values"].get<std::vector<int32_t>>();
                            std::string pkey = kind + "|" + p.name + "|";
                            for (auto dv : dvec) { pkey += std::to_string(dv); pkey.push_back(','); }
                            pkey.push_back('|');
                            for (auto vv : vvec) { pkey += std::to_string(vv); pkey.push_back(','); }
                            auto pit = param_tensor_cache.find(pkey);
                            if (pit != param_tensor_cache.end()) {
                                p.tensorParam = pit->second;
                            } else {
                                dims.push_back(std::move(dvec));
                                vals.push_back(std::move(vvec));
                                pnames.push_back("p_" + std::to_string(param_seq++) + "_" + p.name);
                                p.tensorParam = QNN_TENSOR_INIT;
                                p.tensorParam.v1.name = pnames.back().c_str();
                                p.tensorParam.v1.type = QNN_TENSOR_TYPE_STATIC;
                                p.tensorParam.v1.dataType = kind == "tensor_i32" ? QNN_DATATYPE_INT_32 : QNN_DATATYPE_UINT_32;
                                p.tensorParam.v1.rank = uint32_t(dims.back().size());
                                p.tensorParam.v1.dimensions = dims.back().data();
                                p.tensorParam.v1.memType = QNN_TENSORMEMTYPE_RAW;
                                p.tensorParam.v1.clientBuf = {vals.back().data(), uint32_t(vals.back().size() * 4)};
                                qcheck(rt.api.tensorCreateGraphTensor(graph, &p.tensorParam), pnames.back().c_str());
                                param_tensor_cache.emplace(std::move(pkey), p.tensorParam);
                            }
                        } else {
                            p.paramType = QNN_PARAMTYPE_SCALAR;
                            if (kind == "float") {
                                p.scalarParam.dataType = QNN_DATATYPE_FLOAT_32;
                                p.scalarParam.floatValue = pj["value"];
                            } else if (kind == "bool") {
                                p.scalarParam.dataType = QNN_DATATYPE_BOOL_8;
                                p.scalarParam.bool8Value = pj["value"].get<bool>();
                            } else {
                                p.scalarParam.dataType = QNN_DATATYPE_UINT_32;
                                p.scalarParam.uint32Value = pj["value"];
                            }
                        }
                        params.push_back(p);
                    }
                    Qnn_OpConfig_t oc = QNN_OPCONFIG_INIT;
                    oc.v1.name = name.c_str();
                    oc.v1.packageName = "qti.aisw";
                    oc.v1.typeName = type.c_str();
                    oc.v1.numOfInputs = uint32_t(ins.size());
                    oc.v1.inputTensors = ins.data();
                    oc.v1.numOfOutputs = uint32_t(outs.size());
                    oc.v1.outputTensors = outs.data();
                    oc.v1.numOfParams = uint32_t(params.size());
                    oc.v1.params = params.data();
                    if (validate_ops) {
                        qcheck(rt.api.backendValidateOpConfig(rt.backend, oc), ("validate " + gname + "/" + name + "/" + type).c_str());
                    }
                    qcheck(rt.api.graphAddNode(graph, oc), ("add " + gname + "/" + name + "/" + type).c_str());
                }
                const double t1 = now_ms();
                std::cout << "  Built graph '" << gname << "' (" << nodes.size() << " nodes) in "
                          << (t1 - t0) << " ms; finalizing (opt_level=" << opts.value("opt_level", 3.0f) << ")...\n" << std::flush;
#ifdef HEXEN_DIAGNOSTIC_OPTRACE
                // The HTP schematic is emitted relative to the working directory.
                // The profiler builds this separate executable for a single graph.
                if (graphs_cfg.size()!=1) throw std::runtime_error("Trace one graph per working directory");
                Qnn_ProfileHandle_t trace = nullptr;
                qcheck(rt.api.profileCreate(rt.backend,QNN_PROFILE_LEVEL_DETAILED,&trace),"create finalize trace");
                QnnProfile_Config_t config=QNN_PROFILE_CONFIG_INIT;
                config.option=QNN_PROFILE_CONFIG_OPTION_ENABLE_OPTRACE;
                config.enableOptrace=1;
                const QnnProfile_Config_t* settings[]={&config,nullptr};
                qcheck(rt.api.profileSetConfig(trace,settings),"enable finalize optrace");
                auto status=rt.api.graphFinalize(graph,trace,nullptr);
                rt.api.profileFree(trace);
                qcheck(status,("graphFinalize:" + gname).c_str());
#else
                qcheck(rt.api.graphFinalize(graph, nullptr, nullptr), ("graphFinalize:" + gname).c_str());
#endif
                const double t2 = now_ms();
                per_graph_compile.push_back({
                    {"name", gname},
                    {"build_ms", t1 - t0},
                    {"finalize_ms", t2 - t1},
                    {"num_inputs", pack.it.size()},
                    {"num_outputs", pack.ot.size()},
                    {"graph_options", opts},
                });
                std::cout << "  Finalized graph '" << gname << "' build=" << (t1 - t0)
                          << " ms finalize=" << (t2 - t1) << " ms\n" << std::flush;
            }

            const double t_ser0 = now_ms();
            Qnn_ContextBinarySize_t n = 0, w = 0;
            qcheck(rt.api.contextGetBinarySize(context, &n), "getBinarySize");
            std::vector<uint8_t> bin(n);
            qcheck(rt.api.contextGetBinary(context, bin.data(), n, &w), "getBinary");
            bin.resize(w);
            const double t_ser1 = now_ms();

            auto bin_graphs = inspectAllGraphs(rt, bin);
            Json htp_by_name = Json::object();
            for (const auto& bg : bin_graphs) htp_by_name[bg.name] = bg.htp;

            fs::create_directories(cache_dir);
            writevec(cache_dir / "context.bin", bin);
            savejson(home / "compile.json", Json{
                {"total_compile_ms", t_ser1 - t_all0},
                {"serialize_ms", t_ser1 - t_ser0},
                {"binary_bytes", w},
                {"effective_htp_arch", effective_arch},
                {"offline_htp_arch", offline_arch},
                {"live_platform_caps", {
                    {"queried", live_caps.queried},
                    {"arch", live_caps.arch},
                    {"vtcm_mb", live_caps.vtcm_mb},
                    {"dlbc_support", live_caps.dlbc_support},
                    {"signed_pd", live_caps.signed_pd},
                    {"soc_model", live_caps.soc_model},
                }},
                {"share_mode", share_mode},
                {"context_options", copts},
                {"graphs", per_graph_compile},
                {"compiled_htp", htp_by_name},
            });
            std::cout << "Compiled Unified OK: graphs=" << bin_graphs.size()
                      << " bin=" << std::fixed << std::setprecision(2) << (double(w) / (1024.0 * 1024.0))
                      << " MB total=" << ((t_ser1 - t_all0) / 1000.0) << " s\n" << std::flush;
            rt.api.contextFree(context, nullptr);
            if (device && rt.api.deviceFree) rt.api.deviceFree(device);
            return 0;
        }

        // Load unified context.bin for --bench-multi or --infer-graph
        struct LogicalPartition {
            std::string name;
            Json plan;
            std::vector<std::string> stage_names;
            std::unique_ptr<QnnPartition> part;
            Qnn_Tensor_t* ext_in_tensor = nullptr;
            Qnn_Tensor_t* ext_out_tensor = nullptr;
            uint8_t* in_ptr = nullptr;
            size_t in_size = 0;
            uint8_t* out_ptr = nullptr;
            size_t out_size = 0;
            Json htp = Json::object();
        };
        std::vector<std::unique_ptr<LogicalPartition>> logical_parts;
        std::unordered_map<std::string, LogicalPartition*> logical_by_name;
        std::vector<QnnPartition*> part_inspect_ptrs;

        if (fs::exists(home / "unified_manifest.json")) {
            const Json manifest = readjson(home / "unified_manifest.json");
            if (manifest.contains("graphs") && manifest["graphs"].is_array()) {
                for (const auto& gm : manifest["graphs"]) {
                    if (gm.contains("partition_graphs") && gm["partition_graphs"].is_array() &&
                        !gm["partition_graphs"].empty()) {
                        auto lp = std::make_unique<LogicalPartition>();
                        lp->name = gm.at("name").get<std::string>();
                        if (gm.contains("partition_plan")) lp->plan=gm.at("partition_plan");
                        for (const auto& sn : gm["partition_graphs"]) {
                            lp->stage_names.push_back(sn.get<std::string>());
                        }
                        const std::string sched = gm.value("schedule", std::string{});
                        lp->part = std::make_unique<QnnPartition>(lp->stage_names, sched);
                        part_inspect_ptrs.push_back(lp->part.get());
                        logical_by_name[lp->name] = lp.get();
                        logical_parts.push_back(std::move(lp));
                    }
                }
            }
        }

        const double t_load0 = now_ms();
        auto bin = readbytes(cache_dir / "context.bin");
        auto bin_graphs = inspectAllGraphs(rt, bin, part_inspect_ptrs);
        std::unordered_map<std::string, GraphBinInfo> bin_map;
        for (auto& bg : bin_graphs) bin_map[bg.name] = bg;

        std::deque<QnnHtpContext_CustomConfig_t> c_htp;
        std::deque<QnnContext_Config_t> c_cfgs;
        std::vector<const QnnContext_Config_t*> c_ptrs;
        build_context_configs(copts, true, c_htp, c_cfgs, c_ptrs);

        Qnn_ContextHandle_t context = nullptr;
        qcheck(rt.api.contextCreateFromBinary(rt.backend, nullptr,
                                              c_ptrs.size() > 1 ? c_ptrs.data() : nullptr,
                                              bin.data(), bin.size(), &context, nullptr),
               "contextCreateFromBinary");
        const double load_ms = now_ms() - t_load0;

        PerfGuard perf_guard(rt, gopts_default);
        qnn_ion_shm::IonSharedManager ion_mgr;
        const bool use_ion = gopts_default.value("zero_copy_ion", true) && ion_mgr.init(rt.api, context);

        struct LiveGraph {
            std::string name;
            Qnn_GraphHandle_t handle = nullptr;
            TensorPack pack;
            std::vector<Qnn_Tensor_t> q_in, q_out;
            std::vector<uint8_t*> in_ptrs, out_ptrs;
            std::vector<size_t> in_sizes, out_sizes;
            Json htp;
        };
        std::vector<std::unique_ptr<LiveGraph>> live;
        std::unordered_map<std::string, LiveGraph*> by_name;

        for (const auto& gitem : graphs_cfg) {
            auto lg = std::make_unique<LiveGraph>();
            lg->name = gitem.at("name").get<std::string>();
            const fs::path folder = resolve_graph_folder(lg->name, gitem.at("graph").get<std::string>());
            lg->pack.load(folder, false);
            auto it_b = bin_map.find(lg->name);
            if (it_b == bin_map.end()) throw std::runtime_error("graph missing in context.bin: " + lg->name);
            lg->htp = it_b->second.htp;
            for (auto* x : lg->pack.it) {
                if (it_b->second.in_ids.count(x->name)) x->t.v1.id = it_b->second.in_ids[x->name];
            }
            for (auto* x : lg->pack.ot) {
                if (it_b->second.out_ids.count(x->name)) x->t.v1.id = it_b->second.out_ids[x->name];
            }
            qcheck(rt.api.graphRetrieve(context, lg->name.c_str(), &lg->handle), ("graphRetrieve:" + lg->name).c_str());
            for (size_t i = 0; i < lg->pack.it.size(); ++i) {
                Qnn_Tensor_t qt = gate_buffer(lg->pack.it[i]->t, lg->pack.ib[i].data(), lg->pack.ib[i].size());
                uint8_t* ptr = lg->pack.ib[i].data();
                if (use_ion) {
                    void* shm_p = ion_mgr.register_tensor(qt, lg->pack.it[i]->dims.data(),
                                                          uint32_t(lg->pack.it[i]->dims.size()),
                                                          qt.v1.dataType, lg->pack.ib[i].size());
                    if (shm_p) ptr = static_cast<uint8_t*>(shm_p);
                }
                lg->q_in.push_back(qt);
                lg->in_ptrs.push_back(ptr);
                lg->in_sizes.push_back(lg->pack.ib[i].size());
            }
            for (size_t i = 0; i < lg->pack.ot.size(); ++i) {
                Qnn_Tensor_t qt = gate_buffer(lg->pack.ot[i]->t, lg->pack.ob[i].data(), lg->pack.ob[i].size());
                uint8_t* ptr = lg->pack.ob[i].data();
                if (use_ion) {
                    void* shm_p = ion_mgr.register_tensor(qt, lg->pack.ot[i]->dims.data(),
                                                          uint32_t(lg->pack.ot[i]->dims.size()),
                                                          qt.v1.dataType, lg->pack.ob[i].size());
                    if (shm_p) ptr = static_cast<uint8_t*>(shm_p);
                }
                lg->q_out.push_back(qt);
                lg->out_ptrs.push_back(ptr);
                lg->out_sizes.push_back(lg->pack.ob[i].size());
            }
            by_name[lg->name] = lg.get();
            live.push_back(std::move(lg));
        }

        // Bind logical partitioned graphs over zero-copy FastRPC ION shared memory (or RAW fallback if ION unavailable).
        for (auto& lp : logical_parts) {
            if (by_name.count(lp->name)) continue;
            uint64_t total_spill = 0;
            for (const auto& sn : lp->stage_names) {
                auto it = by_name.find(sn);
                if (it == by_name.end()) {
                    throw std::runtime_error("Partition stage missing in session.json: " + sn);
                }
                total_spill += it->second->htp.value("spill_fill_buffer_bytes", uint64_t(0));
            }
            LiveGraph* first = by_name[lp->stage_names.front()];
            LiveGraph* last = by_name[lp->stage_names.back()];
            if (first->q_in.empty() || last->q_out.empty()) {
                throw std::runtime_error("Invalid partition external boundaries for " + lp->name);
            }
            lp->part->retrieve(rt.api, context);
            lp->ext_in_tensor = &first->q_in[0];
            lp->ext_out_tensor = &last->q_out[0];
            if (use_ion && first->q_in[0].v1.memType == QNN_TENSORMEMTYPE_MEMHANDLE &&
                last->q_out[0].v1.memType == QNN_TENSORMEMTYPE_MEMHANDLE) {
                lp->part->bind(ion_mgr, first->q_in[0], last->q_out[0]);
            } else {
                std::cerr << "  [htp] WARNING: Zero-copy ION unavailable; binding partitioned graph '"
                          << lp->name << "' with RAW FastRPC buffers.\n";
                lp->part->bind_raw();
            }
            lp->in_ptr = first->in_ptrs[0];
            lp->in_size = first->in_sizes[0];
            lp->out_ptr = last->out_ptrs[0];
            lp->out_size = last->out_sizes[0];
            lp->htp = {
                {"spill_fill_buffer_bytes", total_spill},
                {"partition_stages", lp->stage_names.size()},
                {"edge_storage", lp->part->is_raw_mode() ? "raw" : "ion"},
                {"logical_edge_bytes", lp->part->logical_edge_bytes()},
                {"allocated_edge_bytes", lp->part->allocated_ion_bytes()},
                {"reused_slots", lp->part->reused_ion_slots()},
            };
            if (!lp->plan.is_null() &&
                (lp->plan.at("allocated_ion_bytes") != lp->part->allocated_ion_bytes() ||
                 lp->plan.at("logical_edge_bytes") != lp->part->logical_edge_bytes() ||
                 lp->plan.at("reused_ion_slots") != lp->part->reused_ion_slots()))
                throw std::runtime_error("Bound partition memory disagrees with plan for " + lp->name);
        }

        auto exec_named = [&](const std::string& name, const char* tag) {
            auto it_p = logical_by_name.find(name);
            if (it_p != logical_by_name.end() && it_p->second->in_ptr != nullptr) {
                qcheck(it_p->second->part->execute(rt.api, it_p->second->ext_in_tensor, it_p->second->ext_out_tensor), tag);
                return;
            }
            auto it_g = by_name.find(name);
            if (it_g == by_name.end()) throw std::runtime_error("unknown graph: " + name);
            LiveGraph* lg = it_g->second;
            qcheck(rt.api.graphExecute(lg->handle, lg->q_in.data(), uint32_t(lg->q_in.size()),
                                       lg->q_out.data(), uint32_t(lg->q_out.size()), nullptr, nullptr),
                   tag);
        };

#ifdef HEXEN_FLOW_LAB
        if (!use_ion || !trial) throw std::runtime_error("Flow benchmark requires ION and a caller");
        auto invoke=[](void* ctx,const char* name,void** data,const size_t* bytes,size_t n)->double {
            auto& [map,exec]=*static_cast<std::pair<decltype(by_name)*,decltype(exec_named)*>*>(ctx);
            auto it=map->find(name);
            if(it==map->end()) return -1;
            const auto& g=*it->second;
            const auto inputs=g.in_ptrs.size();
            if(inputs+g.out_ptrs.size()!=n) return -2;
            // A null first entry requests a checked borrow of this session's
            // ION slots. Their lifetime ends when the trial callback returns.
            if(!data || !bytes || !n) return -3;
            const bool borrow=!data[0];
            for(size_t i=0;i<n;++i) {
                if((!data[i])!=borrow || bytes[i]!=(i<inputs?g.in_sizes[i]:g.out_sizes[i-inputs])) return -3;
                const auto& t=i<inputs?g.q_in[i]:g.q_out[i-inputs];
                if(t.v1.memType!=QNN_TENSORMEMTYPE_MEMHANDLE) return -4;
            }
            if(borrow) {
                for(size_t i=0;i<n;++i) data[i]=i<inputs?g.in_ptrs[i]:g.out_ptrs[i-inputs];
                return 0;
            }
            for(size_t i=0;i<inputs;++i)
                if(g.in_ptrs[i]!=data[i]) std::memcpy(g.in_ptrs[i],data[i],bytes[i]);
            double start=now_ms();
            try { (*exec)(name,"flow_trial"); } catch(...) { return -5; }
            double ms=now_ms()-start;
            for(size_t i=inputs;i<n;++i)
                if(data[i]!=g.out_ptrs[i-inputs]) std::memcpy(data[i],g.out_ptrs[i-inputs],bytes[i]);
            return ms;
        };
        auto state=std::make_pair(&by_name,&exec_named);
        int status=trial(&state,invoke);
        ion_mgr.release();
        rt.api.contextFree(context,nullptr);
        return status;
#endif
        auto has_named = [&](const std::string& name) -> bool {
            if (by_name.count(name)) return true;
            auto it_p = logical_by_name.find(name);
            return it_p != logical_by_name.end() && it_p->second->in_ptr != nullptr;
        };

        auto run_infer_named = [&](const std::string& name, const fs::path& io_dir) {
            uint8_t* in_ptr = nullptr;
            size_t in_size = 0;
            uint8_t* out_ptr = nullptr;
            size_t out_size = 0;
            if (logical_by_name.count(name) && logical_by_name[name]->in_ptr != nullptr) {
                auto* lp = logical_by_name[name];
                in_ptr = lp->in_ptr;
                in_size = lp->in_size;
                out_ptr = lp->out_ptr;
                out_size = lp->out_size;
            } else {
                auto* lg = by_name.at(name);
                in_ptr = lg->in_ptrs[0];
                in_size = lg->in_sizes[0];
                out_ptr = lg->out_ptrs[0];
                out_size = lg->out_sizes[0];
            }
            const Json mf = readjson(io_dir / "manifest.json");
            for (int w = 0; w < 3; ++w) {
                exec_named(name, "infer warmup");
            }
            Json times_j = Json::array();
            for (const auto& item : mf.at("frames")) {
                auto b = readbytes(io_dir / item.at("in").get<std::string>());
                if (b.size() != in_size) {
                    throw std::runtime_error("input size mismatch: got " + std::to_string(b.size()) +
                                             " want " + std::to_string(in_size));
                }
                memcpy(in_ptr, b.data(), b.size());
                const double t0 = now_ms();
                exec_named(name, "infer exec");
                times_j.push_back(now_ms() - t0);
                std::vector<uint8_t> out_vec(out_ptr, out_ptr + out_size);
                writevec(io_dir / item.at("out").get<std::string>(), out_vec);
            }
            std::cout << "Unified Infer '" << name << "' OK: " << times_j.size() << " frames (ion=" << use_ion << ")\n";
        };

        if (do_infer_all) {
            for (auto& lg : live) {
                const fs::path io_dir = home / ("io_" + lg->name);
                if (fs::exists(io_dir / "manifest.json")) {
                    run_infer_named(lg->name, io_dir);
                }
            }
            for (auto& lp : logical_parts) {
                if (!lp->in_ptr) continue;
                const fs::path io_dir = home / ("io_" + lp->name);
                if (fs::exists(io_dir / "manifest.json")) {
                    run_infer_named(lp->name, io_dir);
                }
            }
            ion_mgr.release();
            rt.api.contextFree(context, nullptr);
            return 0;
        }

        if (do_infer) {
            if (argc < 5) throw std::runtime_error("--infer-graph requires <graph_name> <io_dir>");
            std::wstring wg(argv[3]);
            std::string gname(wg.begin(), wg.end());
            const fs::path io_dir = argv[4];
            if (!has_named(gname)) throw std::runtime_error("unknown graph: " + gname);
            run_infer_named(gname, io_dir);
            ion_mgr.release();
            rt.api.contextFree(context, nullptr);
            return 0;
        }

        // --bench-multi [runs]
        const int runs = argc >= 4 ? std::stoi(argv[3]) : 35;
        for (auto& lg : live) {
            for (size_t i = 0; i < lg->in_ptrs.size(); ++i) {
                for (size_t k = 0; k < lg->in_sizes[i]; ++k)
                    lg->in_ptrs[i][k] = uint8_t((k * 131u + i * 17u) & 0xFFu);
            }
        }

        Json bench_graphs = Json::object();
        auto epoch_ms = [] {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
        };
        for (auto& lg : live) {
            for (int w = 0; w < 10; ++w) {
                qcheck(rt.api.graphExecute(lg->handle, lg->q_in.data(), uint32_t(lg->q_in.size()),
                                           lg->q_out.data(), uint32_t(lg->q_out.size()), nullptr, nullptr),
                       ("warmup:" + lg->name).c_str());
            }
            std::vector<double> times;
            times.reserve(size_t(runs));
            const auto begin_epoch_ms = epoch_ms();
            for (int r = 0; r < runs; ++r) {
                const double t0 = now_ms();
                qcheck(rt.api.graphExecute(lg->handle, lg->q_in.data(), uint32_t(lg->q_in.size()),
                                           lg->q_out.data(), uint32_t(lg->q_out.size()), nullptr, nullptr),
                       ("exec:" + lg->name).c_str());
                times.push_back(now_ms() - t0);
            }
            const auto end_epoch_ms = epoch_ms();
            auto st = stats_from_vec(times);
            std::vector<uint8_t> out_bytes_vec(lg->out_ptrs[0], lg->out_ptrs[0] + lg->out_sizes[0]);
            bench_graphs[lg->name] = {
                {"qnn_ms", st},
                {"timed_epoch_ms", {begin_epoch_ms, end_epoch_ms}},
                {"compiled_htp", lg->htp},
                {"out_sha256", hashbytes(out_bytes_vec)},
            };
            std::cout << "  Graph '" << lg->name << "': med=" << std::fixed << std::setprecision(3)
                      << st["median"].get<double>() << " ms p95=" << st["p95"].get<double>()
                      << " ms spill=" << (lg->htp.value("spill_fill_buffer_bytes", 0.0) / (1024.0 * 1024.0)) << " MB\n"
                      << std::flush;
        }

        // Benchmark logical partitioned graphs (e.g. g_640 -> g_640_p0..p6) end-to-end on zero-copy ION memory.
        for (auto& lp : logical_parts) {
            if (!lp->in_ptr) continue;
            for (size_t k = 0; k < lp->in_size; ++k) {
                lp->in_ptr[k] = uint8_t((k * 131u) & 0xFFu);
            }
            for (int w = 0; w < 10; ++w) {
                qcheck(lp->part->execute(rt.api, lp->ext_in_tensor, lp->ext_out_tensor), ("warmup:" + lp->name).c_str());
            }
            std::vector<double> times;
            times.reserve(size_t(runs));
            const auto begin_epoch_ms = epoch_ms();
            for (int r = 0; r < runs; ++r) {
                const double t0 = now_ms();
                qcheck(lp->part->execute(rt.api, lp->ext_in_tensor, lp->ext_out_tensor), ("exec:" + lp->name).c_str());
                times.push_back(now_ms() - t0);
            }
            const auto end_epoch_ms = epoch_ms();
            auto st = stats_from_vec(times);
            std::vector<uint8_t> out_bytes_vec(lp->out_ptr, lp->out_ptr + lp->out_size);
            bench_graphs[lp->name] = {
                {"qnn_ms", st},
                {"timed_epoch_ms", {begin_epoch_ms, end_epoch_ms}},
                {"compiled_htp", lp->htp},
                {"partition_graphs", lp->stage_names},
                {"out_sha256", hashbytes(out_bytes_vec)},
            };
            std::cout << "  Graph '" << lp->name << "' (partitioned " << lp->stage_names.size()
                      << " stages): med=" << std::fixed << std::setprecision(3)
                      << st["median"].get<double>() << " ms p95=" << st["p95"].get<double>()
                      << " ms spill=" << (lp->htp.value("spill_fill_buffer_bytes", 0.0) / (1024.0 * 1024.0)) << " MB\n"
                      << std::flush;
        }

        // Optional chained 2x back-to-back pairs (declared in session.json "bench_chains": [["g1","g2"], ...])
        Json bench_chains = Json::object();
        if (cfg.contains("bench_chains")) {
            for (const auto& pair : cfg["bench_chains"]) {
                const std::string g1 = pair.at(0).get<std::string>();
                const std::string g2 = pair.at(1).get<std::string>();
                if (!has_named(g1) || !has_named(g2)) continue;
                for (int w = 0; w < 6; ++w) {
                    exec_named(g1, "cw1");
                    exec_named(g2, "cw2");
                }
                std::vector<double> tot_t, a_t, b_t;
                for (int r = 0; r < runs; ++r) {
                    const double t0 = now_ms();
                    exec_named(g1, "ce1");
                    const double t1 = now_ms();
                    exec_named(g2, "ce2");
                    const double t2 = now_ms();
                    a_t.push_back(t1 - t0);
                    b_t.push_back(t2 - t1);
                    tot_t.push_back(t2 - t0);
                }
                const std::string key = g1 + "->" + g2;
                auto st = stats_from_vec(tot_t);
                bench_chains[key] = {
                    {"total_ms", st},
                    {"p1_ms", stats_from_vec(a_t)},
                    {"p2_ms", stats_from_vec(b_t)},
                };
                std::cout << "  Chain '" << key << "': total_med=" << std::fixed << std::setprecision(3)
                          << st["median"].get<double>() << " ms (p1=" << stats_from_vec(a_t)["median"].get<double>()
                          << " + p2=" << stats_from_vec(b_t)["median"].get<double>() << ")\n" << std::flush;
            }
        }

        savejson(home / "bench.json", Json{
            {"runs", runs},
            {"load_ms", load_ms},
            {"zero_copy_ion", use_ion},
            {"perf_status", uint64_t(perf_guard.set_status)},
            {"fixed_power_applied", perf_guard.active && perf_guard.rpc_submitted &&
                perf_guard.dcvs_submitted && perf_guard.hmx_timeout_submitted &&
                perf_guard.set_status == QNN_SUCCESS && perf_guard.hmx_timeout_status == QNN_SUCCESS},
            {"binary_bytes", bin.size()},
            {"graphs", bench_graphs},
            {"chains", bench_chains},
        });
        std::cout << "Unified Bench OK (zero_copy_ion=" << (use_ion ? "YES" : "NO") << "): load="
                  << std::fixed << std::setprecision(1) << load_ms
                  << " ms bin=" << (double(bin.size()) / (1024.0 * 1024.0)) << " MB\n";
        ion_mgr.release();
        rt.api.contextFree(context, nullptr);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        qnn_dep_check::DiagnosticContext dctx;
        dctx.stage = (argc >= 3 && std::wstring(argv[2]) == L"--compile-multi") ? "qnn_compile" : "qnn_bench";
        dctx.error_text = e.what();
        if (argc >= 2) {
            const fs::path hp(argv[1]);
            dctx.bundle_name = hp.filename().string();
        }
        const std::string card = qnn_dep_check::write_community_diagnostic_files({}, dctx);
        std::cerr << "\n[HexEn] Saved sanitized diagnostic card -> results\\diagnostics\\hexen_community_report.md\n"
                  << card << std::flush;
        return 1;
    }
}
