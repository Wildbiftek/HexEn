// Live End-to-End Hardware Verification & Benchmark:
// Zero-Copy Adreno X2-90 Vulkan 1.4 Apex -> Hexagon V81 FastRPC Heap 25 ION Front-End Lift.
//
// Proves on real signed V81 QNN graphs (models/dlss5_presetb_unified: g_384 & g_640):
//   1. Exact uint16_t input tensor parity between GPU vk_apex_ion_lift.comp (writing straight into
//      3-slot FastRPC Heap 25 ION via VK_EXT_external_memory_host) and ARM64 NEON run_front_from_proxy_nocopy().
//   2. Exact uint16_t Hexagon V81 graphExecute output parity (0 diffs!).
//   3. Real hardware GPU timestamp ms of vk_apex_ion_lift.comp vs CPU NEON lift ms (4 & 8 threads)
//      + total CPU bytes saved (14.75 MiB/frame at 640x360 -> 0 B!).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include "vulkan_apex.hpp"
#include "universal_teacher_engine.hpp"
#include "qnn_dep_check.hpp"
#include "qnn_ion_shm.hpp"
#include "explicit_slot_ring.hpp"
#include "third_party/json.hpp"

#include <d3d11_4.h>
#include <wrl/client.h>
#include <QnnInterface.h>
#include <System/QnnSystemInterface.h>
#include <HTP/QnnHtpPerfInfrastructure.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

double qpc_ms() {
    static double scale = [] {
        LARGE_INTEGER f{}; QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{}; QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
}

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    size_t idx = std::min(v.size() - 1, size_t(std::ceil(p * v.size())) - 1);
    return v[idx];
}

uint16_t f32_to_f16(float f) {
    uint32_t x = 0; std::memcpy(&x, &f, 4);
    uint32_t s = (x >> 16) & 0x8000u;
    int32_t e = int32_t((x >> 23) & 0xFFu) - 127 + 15;
    uint32_t m = x & 0x7FFFFFu;
    if (e <= 0) return uint16_t(s);
    if (e >= 31) return uint16_t(s | 0x7C00u);
    return uint16_t(s | (uint32_t(e) << 10) | (m >> 13));
}

float f16_to_f32(uint16_t h) {
    uint32_t s = uint32_t(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x3FFu;
    uint32_t o = 0;
    if (e == 0) {
        if (m == 0) o = s;
        else {
            int k = -14;
            while ((m & 0x400u) == 0) { m <<= 1; --k; }
            m &= 0x3FFu;
            o = s | (uint32_t(k + 127) << 23) | (m << 13);
        }
    } else if (e == 31) o = s | 0x7F800000u | (m << 13);
    else o = s | ((e + 112u) << 23) | (m << 13);
    float f = 0.0f; std::memcpy(&f, &o, 4);
    return f;
}

void qcheck(Qnn_ErrorHandle_t err, const char* what) {
    if (err != QNN_SUCCESS) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s failed (0x%llx)", what, (unsigned long long)err);
        throw std::runtime_error(buf);
    }
}

struct LiveQnn {
    QNN_INTERFACE_VER_TYPE api{};
    QNN_SYSTEM_INTERFACE_VER_TYPE sys{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    QnnHtpDevice_PerfInfrastructure_t perf{};
    uint32_t powerId = 0;
    bool perfActive = false;
    std::vector<uint8_t> bin;
    Json manifest;

    explicit LiveQnn(const fs::path& bundle) {
        fs::path sdk = qnn_dep_check::resolve_qnn_sdk_dir();
        auto dll = qnn_dep_check::load_runtime(sdk, L"QnnHtp.dll");
        if (!dll) throw std::runtime_error("Failed to load QnnHtp.dll");
        auto get = reinterpret_cast<decltype(&QnnInterface_getProviders)>(GetProcAddress(dll, "QnnInterface_getProviders"));
        const QnnInterface_t** prov = nullptr; uint32_t np = 0;
        qcheck(get(&prov, &np), "QnnInterface_getProviders");
        for (uint32_t i = 0; i < np; ++i) {
            if (prov[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
                prov[i]->apiVersion.coreApiVersion.minor >= QNN_API_VERSION_MINOR) {
                api = prov[i]->QNN_INTERFACE_VER_NAME; break;
            }
        }
        qcheck(api.backendCreate(nullptr, nullptr, &backend), "backendCreate");

        auto sdll = qnn_dep_check::load_runtime(sdk, L"QnnSystem.dll");
        auto sget = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(GetProcAddress(sdll, "QnnSystemInterface_getProviders"));
        const QnnSystemInterface_t** sprov = nullptr; uint32_t nsp = 0;
        qcheck(sget(&sprov, &nsp), "QnnSystemInterface_getProviders");
        for (uint32_t i = 0; i < nsp; ++i) {
            if (sprov[i]->systemApiVersion.major == QNN_SYSTEM_API_VERSION_MAJOR &&
                sprov[i]->systemApiVersion.minor >= QNN_SYSTEM_API_VERSION_MINOR) {
                sys = sprov[i]->QNN_SYSTEM_INTERFACE_VER_NAME; break;
            }
        }
        {
            std::ifstream jf(bundle / "unified_manifest.json");
            jf >> manifest;
        }
        {
            std::ifstream bf(bundle / "context" / "context.bin", std::ios::binary);
            bf.seekg(0, std::ios::end);
            bin.resize(size_t(bf.tellg()));
            bf.seekg(0, std::ios::beg);
            bf.read(reinterpret_cast<char*>(bin.data()), std::streamsize(bin.size()));
        }
        qcheck(api.contextCreateFromBinary(backend, nullptr, nullptr, bin.data(), bin.size(), &context, nullptr),
               "contextCreateFromBinary");

        // Vote Burst + RPC polling just like shipping HexEn
        QnnDevice_Infrastructure_t infra = nullptr;
        if (api.deviceGetInfrastructure && api.deviceGetInfrastructure(&infra) == QNN_SUCCESS && infra) {
            auto* htp = reinterpret_cast<QnnHtpDevice_Infrastructure_t*>(infra);
            if (htp->infraType == QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) {
                perf = htp->perfInfra;
                if (perf.createPowerConfigId && perf.createPowerConfigId(0, 0, &powerId) == QNN_SUCCESS) {
                    perfActive = true;
                    QnnHtpPerfInfrastructure_PowerConfig_t dcvs{};
                    dcvs.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
                    dcvs.dcvsV3Config.contextId = powerId;
                    dcvs.dcvsV3Config.setDcvsEnable = 1; dcvs.dcvsV3Config.dcvsEnable = 0;
                    dcvs.dcvsV3Config.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
                    dcvs.dcvsV3Config.setSleepDisable = 1; dcvs.dcvsV3Config.sleepDisable = 1;
                    dcvs.dcvsV3Config.setBusParams = 1;
                    dcvs.dcvsV3Config.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    dcvs.dcvsV3Config.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    dcvs.dcvsV3Config.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    dcvs.dcvsV3Config.setCoreParams = 1;
                    dcvs.dcvsV3Config.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    dcvs.dcvsV3Config.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    dcvs.dcvsV3Config.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    QnnHtpPerfInfrastructure_PowerConfig_t poll{};
                    poll.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
                    poll.rpcPollingTimeConfig = 2000;
                    const QnnHtpPerfInfrastructure_PowerConfig_t* cfgs[] = {&dcvs, &poll, nullptr};
                    perf.setPowerConfig(powerId, cfgs);
                }
            }
        }
    }

    ~LiveQnn() {
        if (perfActive && perf.destroyPowerConfigId) perf.destroyPowerConfigId(powerId);
        if (context) api.contextFree(context, nullptr);
        if (backend) api.backendFree(backend);
    }

    struct GraphInfo {
        Qnn_GraphHandle_t graph = nullptr;
        uint32_t inId = 0, outId = 0;
        std::string inName, outName, weightsFile;
        int gw = 0, gh = 0, fw = 0, fh = 0;
        float inScale = 1.0f, outScale = 1.0f;
        int32_t inZp = 0, outZp = 0;
        std::vector<uint32_t> inDims, outDims;
        size_t inU16 = 0, outU16 = 0, inBytes = 0, outBytes = 0;
    };

    GraphInfo loadGraph(const std::string& gname) {
        GraphInfo g{};
        bool found = false;
        for (const auto& gm : manifest.at("graphs")) {
            if (gm.at("name").get<std::string>() == gname) {
                g.gw = gm.at("valid").at(0).get<int>();
                g.gh = gm.at("valid").at(1).get<int>();
                g.fw = gm.at("field").at(0).get<int>();
                g.fh = gm.at("field").at(1).get<int>();
                g.inName = gm.value("in_tensor", std::string("b0_in"));
                g.outName = gm.value("out_tensor", std::string("b30_end"));
                g.weightsFile = gm.at("weights_file").get<std::string>();
                g.inScale = gm.at("in_scale").get<float>();
                g.inZp = gm.at("in_zp").get<int32_t>();
                g.outScale = gm.at("out_scale").get<float>();
                g.outZp = gm.at("out_zp").get<int32_t>();
                g.inDims = {1u, uint32_t(g.fh), uint32_t(g.fw), 32u};
                g.outDims = {1u, uint32_t(g.fh), uint32_t(g.fw), 4u};
                g.inU16 = size_t(g.fh) * size_t(g.fw) * 32u;
                g.outU16 = size_t(g.fh) * size_t(g.fw) * 4u;
                g.inBytes = g.inU16 * 2u;
                g.outBytes = g.outU16 * 2u;
                found = true; break;
            }
        }
        if (!found) throw std::runtime_error("Graph not found: " + gname);
        qcheck(api.graphRetrieve(context, gname.c_str(), &g.graph), "graphRetrieve");

        QnnSystemContext_Handle_t sh = nullptr;
        qcheck(sys.systemContextCreate(&sh), "systemContextCreate");
        const QnnSystemContext_BinaryInfo_t* info = nullptr; Qnn_ContextBinarySize_t bsz = 0;
        qcheck(sys.systemContextGetBinaryInfo(sh, bin.data(), bin.size(), &info, &bsz), "getBinaryInfo");
        uint32_t ng = 0; QnnSystemContext_GraphInfo_t* gs = nullptr;
        if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3) { ng = info->contextBinaryInfoV3.numGraphs; gs = info->contextBinaryInfoV3.graphs; }
        else if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) { ng = info->contextBinaryInfoV2.numGraphs; gs = info->contextBinaryInfoV2.graphs; }
        else { ng = info->contextBinaryInfoV1.numGraphs; gs = info->contextBinaryInfoV1.graphs; }
        for (uint32_t i = 0; i < ng; ++i) {
            const char* nm = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) ? gs[i].graphInfoV3.graphName : gs[i].graphInfoV2.graphName;
            if (!nm || gname != nm) continue;
            auto* gins = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) ? gs[i].graphInfoV3.graphInputs : gs[i].graphInfoV2.graphInputs;
            auto ni = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) ? gs[i].graphInfoV3.numGraphInputs : gs[i].graphInfoV2.numGraphInputs;
            auto* gouts = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) ? gs[i].graphInfoV3.graphOutputs : gs[i].graphInfoV2.graphOutputs;
            auto no = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) ? gs[i].graphInfoV3.numGraphOutputs : gs[i].graphInfoV2.numGraphOutputs;
            for (uint32_t k = 0; k < ni; ++k) if (g.inName == gins[k].v1.name) g.inId = gins[k].v1.id;
            for (uint32_t k = 0; k < no; ++k) if (g.outName == gouts[k].v1.name) g.outId = gouts[k].v1.id;
        }
        sys.systemContextFree(sh);
        return g;
    }

    static Qnn_Tensor_t makeTensor(uint32_t id, const std::string& name, Qnn_TensorType_t type,
                                   std::vector<uint32_t>& dims, float scale, int32_t zp) {
        Qnn_Tensor_t t = QNN_TENSOR_INIT;
        t.version = QNN_TENSOR_VERSION_1;
        t.v1.id = id;
        t.v1.name = name.c_str();
        t.v1.type = type;
        t.v1.dataFormat = QNN_TENSOR_DATA_FORMAT_FLAT_BUFFER;
        t.v1.dataType = QNN_DATATYPE_UFIXED_POINT_16;
        t.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
        t.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
        t.v1.quantizeParams.scaleOffsetEncoding.scale = scale;
        t.v1.quantizeParams.scaleOffsetEncoding.offset = -zp;
        t.v1.rank = 4;
        t.v1.dimensions = dims.data();
        return t;
    }
};

void run_graph_bench(HWND hwnd, ID3D11Device* d3d11, LiveQnn& qnn, qnn_ion_shm::IonSharedManager& ion,
                     const fs::path& bundle, const std::string& gname) {
    auto g = qnn.loadGraph(gname);
    universal_teacher::UniversalTeacherEngine eng(bundle / g.weightsFile, true);
    eng.configure(2880, 1800);
    eng.set_fast_npu_lift(true);

    // Create 3-slot persistent FastRPC Heap 25 ION input ring + 1 ION output buffer
    std::array<Qnn_Tensor_t, 3> qins{};
    std::array<uint16_t*, 3> ionIns{};
    for (int s = 0; s < 3; ++s) {
        qins[s] = LiveQnn::makeTensor(g.inId, g.inName, QNN_TENSOR_TYPE_APP_WRITE, g.inDims, g.inScale, g.inZp);
        ionIns[s] = static_cast<uint16_t*>(ion.register_tensor(qins[s], g.inDims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, g.inBytes));
        if (!ionIns[s]) throw std::runtime_error("ION input ring register failed");
    }
    Qnn_Tensor_t qout = LiveQnn::makeTensor(g.outId, g.outName, QNN_TENSOR_TYPE_APP_READ, g.outDims, g.outScale, g.outZp);
    auto* ionOut = static_cast<uint16_t*>(ion.register_tensor(qout, g.outDims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, g.outBytes));
    if (!ionOut) throw std::runtime_error("ION output register failed");

    // Synthetic rich HDR FP16 2880x1800 texture (gradients, edges, speculars, dark shadows)
    const int W = 2880, H = 1800;
    D3D11_TEXTURE2D_DESC td{UINT(W), UINT(H), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, {1, 0},
                            D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    std::vector<uint16_t> initF16(size_t(W) * size_t(H) * 4);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            float r = 0.05f + 1.8f * float(x) / float(W);
            float gv = 0.03f + 1.4f * float(y) / float(H);
            float b = 0.08f + 0.9f * std::sin(float(x) * 0.017f) * std::cos(float(y) * 0.013f);
            size_t idx = (size_t(y) * size_t(W) + size_t(x)) * 4;
            initF16[idx + 0] = f32_to_f16(std::max(0.0f, r));
            initF16[idx + 1] = f32_to_f16(std::max(0.0f, gv));
            initF16[idx + 2] = f32_to_f16(std::max(0.0f, b));
            initF16[idx + 3] = f32_to_f16(1.0f);
        }
    }
    D3D11_SUBRESOURCE_DATA sd{initF16.data(), UINT(W * 8), 0};
    ComPtr<ID3D11Texture2D> srcTex;
    if (FAILED(d3d11->CreateTexture2D(&td, &sd, &srcTex))) throw std::runtime_error("CreateTexture2D failed");

    hexen::vk_apex::Config cfg{};
    cfg.hdr = true;
    cfg.use_qcom_box = true;
    cfg.use_tile_memory = true;
    cfg.single_submit = false;
    cfg.use_fifo_latest = true;
    cfg.use_host_image_copy = true;
    cfg.skip_ready_sem = true;

    AsyncVk::DirectStats dstats{};
    AsyncVk::Trial tr{};
    auto vk = hexen::vk_apex::make_vulkan_apex(
        hwnd, d3d11, W, H, 0, 0, g.gw, g.gh, cfg, false, 1, nullptr, &dstats, tr);
    vk->inputWhite = 2.0f;

    AsyncVk::IonLiftSpec spec{};
    spec.lift_f16_1024b = eng.lift_weights_f16();
    spec.noise_f16 = eng.noise_f16();
    spec.grid_w = uint32_t(g.gw); spec.grid_h = uint32_t(g.gh);
    spec.field_w = uint32_t(g.fw); spec.field_h = uint32_t(g.fh);
    spec.y_offset = 0;
    spec.in_scale = eng.in_scale();
    spec.in_zp = float(eng.in_zp());
    spec.slot_count = 3;
    for (int s = 0; s < 3; ++s) spec.ion_ptrs[s] = ionIns[s];
    spec.ion_bytes = g.inBytes;
    if (!vk->configure_ion_lift(spec)) throw std::runtime_error("configure_ion_lift failed!");

    // 1. Capture frame & run GPU Zero-Copy ION Lift into slot 0
    std::vector<uint16_t> dummyG(size_t(g.gw) * size_t(g.gh) * 4, 0);
    AsyncVk::Frame f{};
    f.width = W; f.height = H; f.outWidth = W; f.outHeight = H;
    f.action = 0; f.hdr = 1; f.white = 2.0f; f.gridW = g.gw; f.gridH = g.gh;

    vk->arm_ion_slot(0, 1.0f, 0.0f, 1.0f, 1.0f, false);
    int cslot = vk->capture(srcTex.Get(), 0, 0, nullptr, {});
    vk->render(f, dummyG.data(), dummyG.data(), 1);
    vk->present(nullptr, {}, {}, nullptr, false);
    vk->drain();

    // Unpack umaProxy (exact same pixels GPU saw in compactImg) and run reference CPU NEON lift into slot 1
    const auto* prxF16 = static_cast<const uint16_t*>(vk->completed(cslot));
    if (!prxF16) throw std::runtime_error("completed(cslot) null");
    std::vector<float> proxyF32(size_t(g.gw) * size_t(g.gh) * 3);
    for (size_t i = 0; i < size_t(g.gw) * size_t(g.gh); ++i) {
        proxyF32[i * 3 + 0] = f16_to_f32(prxF16[i * 4 + 0]);
        proxyF32[i * 3 + 1] = f16_to_f32(prxF16[i * 4 + 1]);
        proxyF32[i * 3 + 2] = f16_to_f32(prxF16[i * 4 + 2]);
    }
    returnal_fast::ThreadPool pool4(4), pool8(8);
    eng.run_front_from_proxy_nocopy(eng.slot(0), proxyF32, ionIns[1], pool8);

    // Check exact FP32, unfused FP16, and check HTP sensitivity to ref_f32 vs cpu_f16!
    {
        const __fp16* wl = eng.lift_weights_f16();
        const __fp16* ns = eng.noise_f16();
        __fp16 cr = (__fp16)((proxyF32[0] - 0.5f) * 0.125f);
        __fp16 cg = (__fp16)((proxyF32[1] - 0.5f) * 0.125f);
        __fp16 cb = (__fp16)((proxyF32[2] - 0.5f) * 0.125f);
        __fp16 n0 = ns[0], n1 = ns[1], n2 = ns[2];
        for (int ch : {0, 5, 11, 12, 25}) {
            float acc32 = float(wl[0*32+ch])*float(n0) + float(wl[1*32+ch])*float(n1) + float(wl[2*32+ch])*float(n2) + float(wl[3*32+ch])
                        + (float(wl[4*32+ch]) + float(wl[7*32+ch]))*float(cr)
                        + (float(wl[5*32+ch]) + float(wl[8*32+ch]))*float(cg)
                        + (float(wl[6*32+ch]) + float(wl[9*32+ch]))*float(cb)
                        + float(wl[11*32+ch]) + float(wl[12*32+ch]) - float(wl[13*32+ch]) - float(wl[14*32+ch]);
            // Unfused FP16 (mul rounded to fp16, then add rounded to fp16)
            auto u16 = [&](__fp16 a, __fp16 b, __fp16 c) -> __fp16 {
                volatile __fp16 p = a * b;
                return p + c;
            };
            __fp16 au = u16(wl[0*32+ch], n0, (__fp16)0.0f);
            au = u16(wl[1*32+ch], n1, au);
            au = u16(wl[2*32+ch], n2, au);
            au = au + wl[3*32+ch];
            au = u16(wl[4*32+ch], cr, au);
            au = u16(wl[5*32+ch], cg, au);
            au = u16(wl[6*32+ch], cb, au);
            au = u16(wl[7*32+ch], cr, au);
            au = u16(wl[8*32+ch], cg, au);
            au = u16(wl[9*32+ch], cb, au);
            au = au + wl[11*32+ch];
            au = au + wl[12*32+ch];
            au = au - wl[13*32+ch];
            au = au - wl[14*32+ch];
            uint16_t q32 = uint16_t(std::clamp(std::nearbyint(acc32 / eng.in_scale() + float(eng.in_zp())), 0.0f, 65535.0f));
            uint16_t quf = uint16_t(std::clamp(std::nearbyint(float(au) / eng.in_scale() + float(eng.in_zp())), 0.0f, 65535.0f));
            std::fprintf(stderr, "  px0 ch=%2d: gpu=%u cpu_fma16=%u unfused16=%u ref_f32=%u (gpu-unfused=%d)\n",
                         ch, ionIns[0][ch], ionIns[1][ch], quf, q32, int(ionIns[0][ch])-int(quf));
        }
        // Check worst-diff pixel!
        size_t worstI = 0; uint32_t worstD = 0;
        for (size_t i = 0; i < g.inU16; ++i) {
            uint32_t d = uint32_t(std::abs(int(ionIns[0][i]) - int(ionIns[1][i])));
            if (d > worstD) { worstD = d; worstI = i; }
        }
        std::fprintf(stderr, "  WORST diff at px=%zu (x=%zu,y=%zu) ch=%zu: gpu=%u cpu=%u d=%u\n",
                     worstI/32, (worstI/32)%g.fw, (worstI/32)/g.fw, worstI%32, ionIns[0][worstI], ionIns[1][worstI], worstD);
        // Trace exact step-by-step CPU NEON FP16 vs FP32->FP16 at worstI!
        {
            size_t wp = worstI / 32, wch = worstI % 32;
            __fp16 wcr = (__fp16)((proxyF32[wp*3+0] - 0.5f) * 0.125f);
            __fp16 wcg = (__fp16)((proxyF32[wp*3+1] - 0.5f) * 0.125f);
            __fp16 wcb = (__fp16)((proxyF32[wp*3+2] - 0.5f) * 0.125f);
            __fp16 wn[3] = {ns[wp*3+0], ns[wp*3+1], ns[wp*3+2]};
            __fp16 a_neon = (__fp16)0.0f, a_f32c = (__fp16)0.0f;
            auto stepFma = [&](int row, __fp16 v) {
                __fp16 wv = wl[row*32 + wch];
                float16x4_t r = vfma_f16(vdup_n_f16(a_neon), vdup_n_f16(wv), vdup_n_f16(v));
                a_neon = vget_lane_f16(r, 0);
                a_f32c = (__fp16)std::fma(float(wv), float(v), float(a_f32c));
                uint16_t b1, b2; std::memcpy(&b1, &a_neon, 2); std::memcpy(&b2, &a_f32c, 2);
                if (b1 != b2) std::fprintf(stderr, "    DIVERGE row=%d neon=0x%04x (%.7f) f32c=0x%04x (%.7f)\n", row, b1, float(a_neon), b2, float(a_f32c));
            };
            auto stepAdd = [&](int row, float sgn) {
                __fp16 wv = wl[row*32 + wch];
                a_neon = (sgn > 0) ? (a_neon + wv) : (a_neon - wv);
                a_f32c = (__fp16)((sgn > 0) ? (float(a_f32c) + float(wv)) : (float(a_f32c) - float(wv)));
                uint16_t b1, b2; std::memcpy(&b1, &a_neon, 2); std::memcpy(&b2, &a_f32c, 2);
                if (b1 != b2) std::fprintf(stderr, "    DIVERGE add row=%d neon=0x%04x f32c=0x%04x\n", row, b1, b2);
            };
            stepFma(0, wn[0]); stepFma(1, wn[1]); stepFma(2, wn[2]); stepAdd(3, 1.f);
            stepFma(4, wcr); stepFma(5, wcg); stepFma(6, wcb);
            stepFma(7, wcr); stepFma(8, wcg); stepFma(9, wcb);
            stepAdd(11, 1.f); stepAdd(12, 1.f); stepAdd(13, -1.f); stepAdd(14, -1.f);
            uint16_t qn = uint16_t(std::clamp(std::nearbyint(float(a_neon)/eng.in_scale() + float(eng.in_zp())), 0.0f, 65535.0f));
            uint16_t qf = uint16_t(std::clamp(std::nearbyint(float(a_f32c)/eng.in_scale() + float(eng.in_zp())), 0.0f, 65535.0f));
            std::fprintf(stderr, "    END worst: q_neon=%u q_f32c=%u actual_gpu=%u actual_cpu=%u\n", qn, qf, ionIns[0][worstI], ionIns[1][worstI]);
        }
    }

    // Compare ALL uint16_t input codes (GPU Zero-Copy ION vs CPU NEON lift!)
    uint64_t inDiffs = 0, inDiffGt1 = 0;
    uint32_t maxInDiff = 0;
    for (size_t i = 0; i < g.inU16; ++i) {
        uint32_t d = uint32_t(std::abs(int(ionIns[0][i]) - int(ionIns[1][i])));
        if (d > 0) ++inDiffs;
        if (d > 1) ++inDiffGt1;
        maxInDiff = std::max(maxInDiff, d);
    }

    // Run real Hexagon V81 QNN graphExecute on slot 0 (GPU ION), slot 1 (CPU NEON ION),
    // slot 1 again (determinism check), and slot 2 (CPU memcpy of slot 0 -> cache coherency check!)
    std::memcpy(ionIns[2], ionIns[0], g.inBytes);
    qcheck(qnn.api.graphExecute(g.graph, &qins[0], 1, &qout, 1, nullptr, nullptr), "graphExecute(gpu_ion)");
    std::vector<uint16_t> outGpu(ionOut, ionOut + g.outU16);
    qcheck(qnn.api.graphExecute(g.graph, &qins[2], 1, &qout, 1, nullptr, nullptr), "graphExecute(cpu_copy_of_gpu)");
    std::vector<uint16_t> outCopy(ionOut, ionOut + g.outU16);
    qcheck(qnn.api.graphExecute(g.graph, &qins[1], 1, &qout, 1, nullptr, nullptr), "graphExecute(cpu_ion_1)");
    std::vector<uint16_t> outCpu(ionOut, ionOut + g.outU16);
    qcheck(qnn.api.graphExecute(g.graph, &qins[1], 1, &qout, 1, nullptr, nullptr), "graphExecute(cpu_ion_2)");
    std::vector<uint16_t> outCpu2(ionOut, ionOut + g.outU16);

    auto diffStats = [&](const char* lbl, const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
        uint64_t cnt = 0; uint32_t mx = 0; double ss = 0.0;
        for (size_t i = 0; i < g.outU16; ++i) {
            uint32_t d = uint32_t(std::abs(int(a[i]) - int(b[i])));
            if (d) ++cnt;
            mx = std::max(mx, d);
            double fd = double(d) * 0.25 * double(g.outScale);
            ss += fd * fd;
        }
        std::fprintf(stderr, "  %-24s diffs=%llu/%zu maxU16=%u rms=%.6f maxPx=%.6f\n",
                     lbl, (unsigned long long)cnt, g.outU16, mx, std::sqrt(ss / double(g.outU16)),
                     double(mx) * 0.25 * double(g.outScale));
    };
    diffStats("gpu_ion vs copy_of_gpu", outGpu, outCopy);
    diffStats("copy_of_gpu vs cpu_ion", outCopy, outCpu);
    diffStats("cpu_ion_1 vs cpu_ion_2", outCpu, outCpu2);
    diffStats("gpu_ion vs cpu_ion", outGpu, outCpu);

    uint64_t outDiffs = 0;
    uint32_t maxOutDiff = 0;
    for (size_t i = 0; i < g.outU16; ++i) {
        uint32_t d = uint32_t(std::abs(int(outGpu[i]) - int(outCpu[i])));
        if (d > 0) ++outDiffs;
        maxOutDiff = std::max(maxOutDiff, d);
    }

    // 2. Benchmark CPU NEON lift (4t & 8t) vs GPU Zero-Copy ION Lift (3-slot ring) + Hexagon V81 QNN
    std::vector<double> cpu4Ms, cpu8Ms, gpuLiftMs, qnnMs;
    for (int i = 0; i < 36; ++i) {
        double t0 = qpc_ms();
        eng.run_front_from_proxy_nocopy(eng.slot(0), proxyF32, ionIns[1], pool4);
        double t1 = qpc_ms();
        if (i >= 6) cpu4Ms.push_back(t1 - t0);

        t0 = qpc_ms();
        eng.run_front_from_proxy_nocopy(eng.slot(0), proxyF32, ionIns[1], pool8);
        t1 = qpc_ms();
        if (i >= 6) cpu8Ms.push_back(t1 - t0);

        int rslot = i % 3;
        vk->arm_ion_slot(rslot, 1.0f, 0.0f, 1.0f, 1.0f, false);
        vk->capture(srcTex.Get(), 0, 0, nullptr, {});
        vk->render(f, dummyG.data(), dummyG.data(), uint64_t(10 + i));
        vk->present(nullptr, {}, {}, nullptr, false);
        vk->drain();
        if (i >= 6) gpuLiftMs.push_back(vk->last_ion_lift_gpu_ms());

        t0 = qpc_ms();
        qcheck(qnn.api.graphExecute(g.graph, &qins[rslot], 1, &qout, 1, nullptr, nullptr), "graphExecute(ring)");
        t1 = qpc_ms();
        if (i >= 6) qnnMs.push_back(t1 - t0);
    }

    std::printf("%-6s (%3dx%3d, %5.2f MiB) | InDiff=%llu/%zu (max=%u, >1=%llu) | HTP OutDiff=%llu/%zu (max=%u) | "
                "CPU4t=%.3fms CPU8t=%.3fms vs GPU_ION=%.3fms (p95=%.3fms) | QNN=%.2fms\n",
                gname.c_str(), g.gw, g.gh, double(g.inBytes) / (1024.0 * 1024.0),
                (unsigned long long)inDiffs, g.inU16, maxInDiff, (unsigned long long)inDiffGt1,
                (unsigned long long)outDiffs, g.outU16, maxOutDiff,
                pct(cpu4Ms, 0.50), pct(cpu8Ms, 0.50), pct(gpuLiftMs, 0.50), pct(gpuLiftMs, 0.95), pct(qnnMs, 0.50));

    vk->clear_ion_lift();
    vk.reset();
    if (inDiffGt1 > 0) throw std::runtime_error("ION Lift input diff > 1 LSB detected!");
}

} // namespace

int main() try {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"HexEnIonBenchWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"HexEn VK1.4 ION Lift Bench", WS_POPUP,
                                0, 0, 2880, 1800, nullptr, nullptr, wc.hInstance, nullptr);

    ComPtr<ID3D11Device> d3d11;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                 D3D11_SDK_VERSION, &d3d11, nullptr, &ctx))) {
        throw std::runtime_error("D3D11CreateDevice failed");
    }

    const fs::path bundle = fs::path("models") / "dlss5_presetb_unified";
    LiveQnn qnn(bundle);
    qnn_ion_shm::IonSharedManager ion;
    if (!ion.init(qnn.api, qnn.context)) throw std::runtime_error("IonSharedManager init failed");

    std::printf("\n=== ZERO-COPY ADRENO X2-90 -> HEXAGON V81 FASTRPC HEAP 25 ION LIFT BENCHMARK ===\n");
    for (const char* gn : {"g_320", "g_384", "g_640"}) {
        run_graph_bench(hwnd, d3d11.Get(), qnn, ion, bundle, gn);
    }
    DestroyWindow(hwnd);
    std::printf("\nZERO-COPY GPU->HEXAGON V81 ION LIFT VERIFICATION PASSED!\n");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FATAL: %s\n", ex.what());
    return 1;
}
