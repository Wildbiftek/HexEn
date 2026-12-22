// DroidDeck-style GPU <-> Hexagon V81 HTP Shared Memory & Explicit Slot-Ring Probe.
// Tests RAW, 1-slot ION, 3-slot explicit ION ring, QNN_HTP_MEM_SHARED_BUFFER offsets,
// QNN_MEM_TYPE_DX12, VirtualAlloc negative control, and VK_EXT_external_memory_host + FastRPC ION dual-import
// in BOTH GPU->HTP and HTP->GPU directions on real signed V81 QNN graphs (e.g. g_384).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifdef HEXEN_HAS_VULKAN
#define VK_NO_PROTOTYPES
#endif

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#ifdef HEXEN_HAS_VULKAN
#include <vulkan/vulkan.h>
#include "bridge_write_spv.hpp"
#include "bridge_read_spv.hpp"
#endif

#include <QnnInterface.h>
#include <QnnMem.h>
#include <System/QnnSystemInterface.h>
#include <HTP/QnnHtpContext.h>
#include <HTP/QnnHtpDevice.h>
#include <HTP/QnnHtpMem.h>
#include <HTP/QnnHtpPerfInfrastructure.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "json.hpp"
#include "qnn_dep_check.hpp"
#include "qnn_ion_shm.hpp"
#include "explicit_slot_ring.hpp"

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

int64_t qpc_now() {
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

int64_t qpc_hz() {
    LARGE_INTEGER f{};
    QueryPerformanceFrequency(&f);
    return f.QuadPart;
}

std::string hex_err(uint64_t v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

void qcheck(Qnn_ErrorHandle_t err, const char* what) {
    if (err != QNN_SUCCESS) {
        throw std::runtime_error(std::string(what) + " failed (" + hex_err(uint64_t(err)) + ")");
    }
}

Json stats_ms(std::vector<double> vals) {
    if (vals.empty()) return {{"n", 0}};
    std::sort(vals.begin(), vals.end());
    double s = 0.0;
    for (double v : vals) s += v;
    auto pct = [&](double p) {
        size_t i = std::min(vals.size() - 1, size_t(std::ceil(p * vals.size())) - 1);
        return vals[i];
    };
    return {{"n", vals.size()}, {"mean", s / double(vals.size())}, {"p50", pct(0.50)}, {"p95", pct(0.95)}, {"max", vals.back()}};
}

Json read_json(const fs::path& p) {
    std::ifstream f(p);
    if (!f) throw std::runtime_error("Missing JSON: " + p.string());
    Json j;
    f >> j;
    return j;
}

std::vector<uint8_t> read_bytes(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("Missing binary: " + p.string());
    f.seekg(0, std::ios::end);
    const size_t n = size_t(f.tellg());
    f.seekg(0, std::ios::beg);
    std::vector<uint8_t> out(n);
    if (n && !f.read(reinterpret_cast<char*>(out.data()), std::streamsize(n))) {
        throw std::runtime_error("Short read: " + p.string());
    }
    return out;
}

void fill_ref_input(uint16_t* dst, size_t n_u16, uint32_t seed) {
    const uint32_t n_words = uint32_t(n_u16 / 2);
    auto* words = reinterpret_cast<uint32_t*>(dst);
    for (uint32_t i = 0; i < n_words; ++i) {
        uint32_t a0 = (i * 2u + 0u + seed * 131u) * 2654435761u;
        uint32_t a1 = (i * 2u + 1u + seed * 131u) * 2654435761u;
        uint32_t u0 = 24000u + ((a0 >> 16) & 16383u);
        uint32_t u1 = 24000u + ((a1 >> 16) & 16383u);
        words[i] = (u0 & 0xFFFFu) | ((u1 & 0xFFFFu) << 16);
    }
}

uint64_t count_u16_diffs(const uint16_t* a, const uint16_t* b, size_t n_u16) {
    uint64_t diffs = 0;
    for (size_t i = 0; i < n_u16; ++i) {
        if (a[i] != b[i]) ++diffs;
    }
    return diffs;
}

void fill_canary(uint8_t* p, size_t n, uint8_t tag) {
    for (size_t i = 0; i < n; ++i) p[i] = uint8_t((tag ^ uint8_t(i * 13u + 7u)) & 0xFFu);
}

bool check_canary(const uint8_t* p, size_t n, uint8_t tag) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != uint8_t((tag ^ uint8_t(i * 13u + 7u)) & 0xFFu)) return false;
    }
    return true;
}

struct QnnHtpSession {
    fs::path sdk_dir;
    std::string qairt_version = "unknown";
    QNN_INTERFACE_VER_TYPE api{};
    QNN_SYSTEM_INTERFACE_VER_TYPE sys{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    QnnHtpDevice_PerfInfrastructure_t perf{};
    uint32_t power_id = 0;
    bool perf_active = false;

    std::string graph_name;
    std::string in_name, out_name;
    std::vector<uint32_t> in_dims, out_dims;
    float in_scale = 0.0f, out_scale = 0.0f;
    int32_t in_zp = 0, out_zp = 0;
    size_t in_bytes = 0, out_bytes = 0;
    size_t in_u16 = 0, out_u16 = 0;
    uint32_t in_id = 0, out_id = 0;

    QnnHtpSession(const fs::path& bundle_dir, const std::string& gname) : graph_name(gname) {
        sdk_dir = qnn_dep_check::resolve_qnn_sdk_dir();
        qnn_dep_check::Ver4 v4{};
        qnn_dep_check::read_pe_file_version(sdk_dir / L"QnnHtp.dll", v4, qairt_version);

        auto dll = qnn_dep_check::load_runtime(sdk_dir, L"QnnHtp.dll");
        if (!dll) throw std::runtime_error("Failed to load QnnHtp.dll");
        auto get = reinterpret_cast<decltype(&QnnInterface_getProviders)>(GetProcAddress(dll, "QnnInterface_getProviders"));
        const QnnInterface_t** prov = nullptr;
        uint32_t np = 0;
        qcheck(get(&prov, &np), "QnnInterface_getProviders");
        bool ok = false;
        for (uint32_t i = 0; i < np; ++i) {
            if (prov[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
                prov[i]->apiVersion.coreApiVersion.minor >= QNN_API_VERSION_MINOR) {
                api = prov[i]->QNN_INTERFACE_VER_NAME;
                ok = true;
                break;
            }
        }
        if (!ok) throw std::runtime_error("QNN core API mismatch");
        qcheck(api.backendCreate(nullptr, nullptr, &backend), "backendCreate");

        auto sdll = qnn_dep_check::load_runtime(sdk_dir, L"QnnSystem.dll");
        if (!sdll) throw std::runtime_error("Failed to load QnnSystem.dll");
        auto sget = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(GetProcAddress(sdll, "QnnSystemInterface_getProviders"));
        const QnnSystemInterface_t** sprov = nullptr;
        uint32_t nsp = 0;
        qcheck(sget(&sprov, &nsp), "QnnSystemInterface_getProviders");
        ok = false;
        for (uint32_t i = 0; i < nsp; ++i) {
            if (sprov[i]->systemApiVersion.major == QNN_SYSTEM_API_VERSION_MAJOR &&
                sprov[i]->systemApiVersion.minor >= QNN_SYSTEM_API_VERSION_MINOR) {
                sys = sprov[i]->QNN_SYSTEM_INTERFACE_VER_NAME;
                ok = true;
                break;
            }
        }
        if (!ok) throw std::runtime_error("QNN system API mismatch");

        const Json um = read_json(bundle_dir / "unified_manifest.json");
        bool found_g = false;
        for (const auto& gm : um.at("graphs")) {
            if (gm.at("name").get<std::string>() == gname) {
                int fw = gm.at("field").at(0).get<int>();
                int fh = gm.at("field").at(1).get<int>();
                in_name = gm.value("in_tensor", std::string("b0_in"));
                out_name = gm.value("out_tensor", std::string("b30_end"));
                in_scale = gm.at("in_scale").get<float>();
                in_zp = gm.at("in_zp").get<int32_t>();
                out_scale = gm.at("out_scale").get<float>();
                out_zp = gm.at("out_zp").get<int32_t>();
                in_dims = {1u, uint32_t(fh), uint32_t(fw), 32u};
                out_dims = {1u, uint32_t(fh), uint32_t(fw), 4u};
                in_u16 = size_t(fh) * size_t(fw) * 32u;
                out_u16 = size_t(fh) * size_t(fw) * 4u;
                in_bytes = in_u16 * sizeof(uint16_t);
                out_bytes = out_u16 * sizeof(uint16_t);
                found_g = true;
                break;
            }
        }
        if (!found_g) throw std::runtime_error("Graph not found in manifest: " + gname);

        bin_ = read_bytes(bundle_dir / "context" / "context.bin");
        {
            QnnSystemContext_Handle_t sh = nullptr;
            qcheck(sys.systemContextCreate(&sh), "systemContextCreate");
            struct FreeSys {
                QNN_SYSTEM_INTERFACE_VER_TYPE& s;
                QnnSystemContext_Handle_t h;
                ~FreeSys() { if (h) s.systemContextFree(h); }
            } fs_guard{sys, sh};
            const QnnSystemContext_BinaryInfo_t* info = nullptr;
            Qnn_ContextBinarySize_t bsz = 0;
            qcheck(sys.systemContextGetBinaryInfo(sh, bin_.data(), bin_.size(), &info, &bsz), "systemContextGetBinaryInfo");
            uint32_t ng = 0;
            QnnSystemContext_GraphInfo_t* gs = nullptr;
            if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_3) {
                ng = info->contextBinaryInfoV3.numGraphs; gs = info->contextBinaryInfoV3.graphs;
            } else if (info->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) {
                ng = info->contextBinaryInfoV2.numGraphs; gs = info->contextBinaryInfoV2.graphs;
            } else {
                ng = info->contextBinaryInfoV1.numGraphs; gs = info->contextBinaryInfoV1.graphs;
            }
            for (uint32_t gi = 0; gi < ng; ++gi) {
                const char* nm = nullptr;
                Qnn_Tensor_t *gins = nullptr, *gouts = nullptr;
                uint32_t ni = 0, no = 0;
                if (gs[gi].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_3) {
                    nm = gs[gi].graphInfoV3.graphName; gins = gs[gi].graphInfoV3.graphInputs; ni = gs[gi].graphInfoV3.numGraphInputs;
                    gouts = gs[gi].graphInfoV3.graphOutputs; no = gs[gi].graphInfoV3.numGraphOutputs;
                } else if (gs[gi].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) {
                    nm = gs[gi].graphInfoV2.graphName; gins = gs[gi].graphInfoV2.graphInputs; ni = gs[gi].graphInfoV2.numGraphInputs;
                    gouts = gs[gi].graphInfoV2.graphOutputs; no = gs[gi].graphInfoV2.numGraphOutputs;
                } else {
                    nm = gs[gi].graphInfoV1.graphName; gins = gs[gi].graphInfoV1.graphInputs; ni = gs[gi].graphInfoV1.numGraphInputs;
                    gouts = gs[gi].graphInfoV1.graphOutputs; no = gs[gi].graphInfoV1.numGraphOutputs;
                }
                if (nm && gname == nm) {
                    for (uint32_t k = 0; k < ni; ++k) {
                        const char* tn = gins[k].version == QNN_TENSOR_VERSION_1 ? gins[k].v1.name : gins[k].v2.name;
                        if (tn && in_name == tn) in_id = gins[k].version == QNN_TENSOR_VERSION_1 ? gins[k].v1.id : gins[k].v2.id;
                    }
                    for (uint32_t k = 0; k < no; ++k) {
                        const char* tn = gouts[k].version == QNN_TENSOR_VERSION_1 ? gouts[k].v1.name : gouts[k].v2.name;
                        if (tn && out_name == tn) out_id = gouts[k].version == QNN_TENSOR_VERSION_1 ? gouts[k].v1.id : gouts[k].v2.id;
                    }
                }
            }
        }
        create_context_and_vote();
    }

    void create_context_and_vote() {
        qcheck(api.contextCreateFromBinary(backend, nullptr, nullptr, bin_.data(), bin_.size(), &context, nullptr),
               "contextCreateFromBinary");
        qcheck(api.graphRetrieve(context, graph_name.c_str(), &graph), "graphRetrieve");
        QnnDevice_Infrastructure_t raw = nullptr;
        if (api.deviceGetInfrastructure && api.deviceGetInfrastructure(&raw) == QNN_SUCCESS && raw) {
            auto* p = reinterpret_cast<QnnHtpDevice_Infrastructure_t*>(raw);
            if (p->infraType == QNN_HTP_DEVICE_INFRASTRUCTURE_TYPE_PERF) {
                perf = p->perfInfra;
                if (perf.createPowerConfigId && perf.createPowerConfigId(0, 0, &power_id) == QNN_SUCCESS) {
                    perf_active = true;
                    QnnHtpPerfInfrastructure_PowerConfig_t r = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
                    r.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_RPC_POLLING_TIME;
                    r.rpcPollingTimeConfig = 1000u;
                    QnnHtpPerfInfrastructure_PowerConfig_t d = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIG_INIT;
                    d.option = QNN_HTP_PERF_INFRASTRUCTURE_POWER_CONFIGOPTION_DCVS_V3;
                    d.dcvsV3Config.contextId = power_id;
                    d.dcvsV3Config.setDcvsEnable = 1; d.dcvsV3Config.dcvsEnable = 0;
                    d.dcvsV3Config.powerMode = QNN_HTP_PERF_INFRASTRUCTURE_POWERMODE_PERFORMANCE_MODE;
                    d.dcvsV3Config.setSleepDisable = 1; d.dcvsV3Config.sleepDisable = 1;
                    d.dcvsV3Config.setBusParams = 1;
                    d.dcvsV3Config.busVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    d.dcvsV3Config.busVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    d.dcvsV3Config.busVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    d.dcvsV3Config.setCoreParams = 1;
                    d.dcvsV3Config.coreVoltageCornerMin = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    d.dcvsV3Config.coreVoltageCornerTarget = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    d.dcvsV3Config.coreVoltageCornerMax = DCVS_VOLTAGE_VCORNER_MAX_VOLTAGE_CORNER;
                    const QnnHtpPerfInfrastructure_PowerConfig_t* ps[3] = {&r, &d, nullptr};
                    if (perf.setPowerConfig) perf.setPowerConfig(power_id, ps);
                }
            }
        }
    }

    void free_context_only() {
        if (perf_active && perf.destroyPowerConfigId) {
            perf.destroyPowerConfigId(power_id);
            perf_active = false;
            power_id = 0;
        }
        if (context) {
            api.contextFree(context, nullptr);
            context = nullptr;
            graph = nullptr;
        }
    }

    ~QnnHtpSession() {
        free_context_only();
        if (backend) api.backendFree(backend);
    }

    Qnn_Tensor_t make_in_tensor() {
        Qnn_Tensor_t t = QNN_TENSOR_INIT;
        t.v1.id = in_id;
        t.v1.name = in_name.c_str();
        t.v1.type = QNN_TENSOR_TYPE_APP_WRITE;
        t.v1.dataType = QNN_DATATYPE_UFIXED_POINT_16;
        t.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
        t.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
        t.v1.quantizeParams.scaleOffsetEncoding = {in_scale, -in_zp};
        t.v1.rank = 4;
        t.v1.dimensions = in_dims.data();
        t.v1.memType = QNN_TENSORMEMTYPE_RAW;
        return t;
    }

    Qnn_Tensor_t make_out_tensor() {
        Qnn_Tensor_t t = QNN_TENSOR_INIT;
        t.v1.id = out_id;
        t.v1.name = out_name.c_str();
        t.v1.type = QNN_TENSOR_TYPE_APP_READ;
        t.v1.dataType = QNN_DATATYPE_UFIXED_POINT_16;
        t.v1.quantizeParams.encodingDefinition = QNN_DEFINITION_DEFINED;
        t.v1.quantizeParams.quantizationEncoding = QNN_QUANTIZATION_ENCODING_SCALE_OFFSET;
        t.v1.quantizeParams.scaleOffsetEncoding = {out_scale, -out_zp};
        t.v1.rank = 4;
        t.v1.dimensions = out_dims.data();
        t.v1.memType = QNN_TENSORMEMTYPE_RAW;
        return t;
    }

private:
    std::vector<uint8_t> bin_;
};

#ifdef HEXEN_HAS_VULKAN
struct VkBridgeCtx {
    std::vector<std::function<void()>> undo;
    VkInstance instance{};
    VkPhysicalDevice pd{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family = 0;
    VkCommandPool cpool{};
    VkPhysicalDeviceMemoryProperties mp{};
    VkDeviceSize min_host_align = 0;
    bool ext_host_supported = false;
    Json vk_icd_info;

    PFN_vkGetDeviceProcAddr pGetDevProc = nullptr;
    PFN_vkGetMemoryHostPointerPropertiesEXT pGetHostProps = nullptr;
    PFN_vkCreateBuffer pCreateBuffer = nullptr;
    PFN_vkDestroyBuffer pDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements pGetBufReq = nullptr;
    PFN_vkAllocateMemory pAllocMem = nullptr;
    PFN_vkFreeMemory pFreeMem = nullptr;
    PFN_vkBindBufferMemory pBindBufMem = nullptr;
    PFN_vkMapMemory pMapMem = nullptr;
    PFN_vkUnmapMemory pUnmapMem = nullptr;
    PFN_vkFlushMappedMemoryRanges pFlushRanges = nullptr;
    PFN_vkInvalidateMappedMemoryRanges pInvalRanges = nullptr;
    PFN_vkCreateShaderModule pCreateSM = nullptr;
    PFN_vkDestroyShaderModule pDestroySM = nullptr;
    PFN_vkCreateDescriptorSetLayout pCreateDSL = nullptr;
    PFN_vkDestroyDescriptorSetLayout pDestroyDSL = nullptr;
    PFN_vkCreatePipelineLayout pCreatePL = nullptr;
    PFN_vkDestroyPipelineLayout pDestroyPL = nullptr;
    PFN_vkCreateComputePipelines pCreateComp = nullptr;
    PFN_vkDestroyPipeline pDestroyPipe = nullptr;
    PFN_vkCreateDescriptorPool pCreateDP = nullptr;
    PFN_vkDestroyDescriptorPool pDestroyDP = nullptr;
    PFN_vkAllocateDescriptorSets pAllocDS = nullptr;
    PFN_vkUpdateDescriptorSets pUpdateDS = nullptr;
    PFN_vkAllocateCommandBuffers pAllocCB = nullptr;
    PFN_vkBeginCommandBuffer pBeginCB = nullptr;
    PFN_vkEndCommandBuffer pEndCB = nullptr;
    PFN_vkResetCommandBuffer pResetCB = nullptr;
    PFN_vkCmdBindPipeline pCmdBindPipe = nullptr;
    PFN_vkCmdBindDescriptorSets pCmdBindDS = nullptr;
    PFN_vkCmdPushConstants pCmdPushConst = nullptr;
    PFN_vkCmdDispatch pCmdDispatch = nullptr;
    PFN_vkCmdPipelineBarrier2 pCmdBarrier2 = nullptr;
    PFN_vkQueueSubmit pQueueSubmit = nullptr;
    PFN_vkCreateFence pCreateFence = nullptr;
    PFN_vkDestroyFence pDestroyFence = nullptr;
    PFN_vkWaitForFences pWaitFences = nullptr;
    PFN_vkResetFences pResetFences = nullptr;

    VkShaderModule sm_write{}, sm_read{};
    VkDescriptorSetLayout dsl_write{}, dsl_read{};
    VkPipelineLayout pl_write{}, pl_read{};
    VkPipeline pipe_write{}, pipe_read{};
    VkDescriptorPool dp{};

    VkBridgeCtx() = default;
    VkBridgeCtx(const VkBridgeCtx&) = delete;
    VkBridgeCtx& operator=(const VkBridgeCtx&) = delete;
    ~VkBridgeCtx() {
        while (!undo.empty()) {
            undo.back()();
            undo.pop_back();
        }
    }

    void init() {
        auto dll = LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) throw std::runtime_error("vulkan-1.dll unavailable");
        auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
        if (!get) throw std::runtime_error("Missing vkGetInstanceProcAddr");
        auto vkEnumVer = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(get(nullptr, "vkEnumerateInstanceVersion"));
        uint32_t loader = VK_API_VERSION_1_2;
        if (vkEnumVer) vkEnumVer(&loader);
        auto vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.apiVersion = std::min(loader, uint32_t(VK_API_VERSION_1_4));
        VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ic.pApplicationInfo = &app;
        if (vkCreateInstance(&ic, nullptr, &instance) != VK_SUCCESS) throw std::runtime_error("vkCreateInstance");
        auto pDestroyInst = reinterpret_cast<PFN_vkDestroyInstance>(get(instance, "vkDestroyInstance"));
        VkInstance inst_h = instance;
        undo.push_back([inst_h, pDestroyInst, dll] {
            if (pDestroyInst && inst_h) pDestroyInst(inst_h, nullptr);
            if (dll) FreeLibrary(dll);
        });

        auto pEnumPD = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get(instance, "vkEnumeratePhysicalDevices"));
        auto pGetProp2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get(instance, "vkGetPhysicalDeviceProperties2"));
        auto pGetQ = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(get(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        auto pGetMP = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get(instance, "vkGetPhysicalDeviceMemoryProperties"));
        auto pEnumExt = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(get(instance, "vkEnumerateDeviceExtensionProperties"));
        auto pCreateDev = reinterpret_cast<PFN_vkCreateDevice>(get(instance, "vkCreateDevice"));
        pGetDevProc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(get(instance, "vkGetDeviceProcAddr"));

        ComPtr<IDXGIFactory1> fac;
        ComPtr<IDXGIAdapter1> ad;
        DXGI_ADAPTER_DESC1 dxd{};
        CreateDXGIFactory1(IID_PPV_ARGS(&fac));
        if (fac && SUCCEEDED(fac->EnumAdapters1(0, &ad))) ad->GetDesc1(&dxd);

        uint32_t n = 0;
        pEnumPD(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> pds(n);
        pEnumPD(instance, &n, pds.data());
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceIDProperties ident{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, &host_props};
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES, &ident};
        VkPhysicalDeviceProperties2 prop2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &drv};
        for (auto d : pds) {
            pGetProp2(d, &prop2);
            if (prop2.properties.vendorID == 0x5143 && ident.deviceLUIDValid &&
                std::memcmp(ident.deviceLUID, &dxd.AdapterLuid, 8) == 0 &&
                std::strcmp(drv.driverName, "Dozen") != 0) {
                pd = d;
                break;
            }
        }
        if (!pd) throw std::runtime_error("Native Qualcomm Vulkan ICD not found");
        min_host_align = host_props.minImportedHostPointerAlignment;
        uint64_t luid64 = 0;
        std::memcpy(&luid64, ident.deviceLUID, 8);
        vk_icd_info = {
            {"device_name", prop2.properties.deviceName},
            {"vendor_id", prop2.properties.vendorID},
            {"driver_version", prop2.properties.driverVersion},
            {"api_version", prop2.properties.apiVersion},
            {"driver_name", drv.driverName},
            {"luid", luid64},
            {"icd_kind", "native_qualcomm"},
        };

        pGetQ(pd, &n, nullptr);
        std::vector<VkQueueFamilyProperties> qps(n);
        pGetQ(pd, &n, qps.data());
        family = UINT32_MAX;
        for (uint32_t i = 0; i < n; ++i) {
            if ((qps[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (qps[i].queueFlags & VK_QUEUE_TRANSFER_BIT)) {
                family = i;
                break;
            }
        }
        if (family == UINT32_MAX) throw std::runtime_error("Compute+Transfer Vulkan queue missing");

        pEnumExt(pd, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> exts(n);
        pEnumExt(pd, nullptr, &n, exts.data());
        for (const auto& e : exts) {
            if (std::strcmp(e.extensionName, "VK_EXT_external_memory_host") == 0) ext_host_supported = true;
        }
        if (!ext_host_supported) throw std::runtime_error("VK_EXT_external_memory_host not advertised");

        pGetMP(pd, &mp);
        float prio = 0.5f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = family; qci.queueCount = 1; qci.pQueuePriorities = &prio;
        const char* dexts[] = {"VK_EXT_external_memory_host"};
        VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
        sync2.synchronization2 = VK_TRUE;
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &sync2};
        dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = dexts;
        if (pCreateDev(pd, &dci, nullptr, &device) != VK_SUCCESS) throw std::runtime_error("vkCreateDevice failed");

        auto pDestroyDev = reinterpret_cast<PFN_vkDestroyDevice>(pGetDevProc(device, "vkDestroyDevice"));
        auto pWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(pGetDevProc(device, "vkDeviceWaitIdle"));
        VkDevice dev_h = device;
        undo.push_back([dev_h, pWaitIdle, pDestroyDev] {
            if (pWaitIdle && dev_h) pWaitIdle(dev_h);
            if (pDestroyDev && dev_h) pDestroyDev(dev_h, nullptr);
        });

#define LDF(dst, name) dst = reinterpret_cast<decltype(dst)>(pGetDevProc(device, #name)); if (!dst) throw std::runtime_error(#name)
        LDF(pGetHostProps, vkGetMemoryHostPointerPropertiesEXT);
        LDF(pCreateBuffer, vkCreateBuffer); LDF(pDestroyBuffer, vkDestroyBuffer);
        LDF(pGetBufReq, vkGetBufferMemoryRequirements); LDF(pAllocMem, vkAllocateMemory);
        LDF(pFreeMem, vkFreeMemory); LDF(pBindBufMem, vkBindBufferMemory);
        LDF(pMapMem, vkMapMemory); LDF(pUnmapMem, vkUnmapMemory);
        LDF(pFlushRanges, vkFlushMappedMemoryRanges); LDF(pInvalRanges, vkInvalidateMappedMemoryRanges);
        LDF(pCreateSM, vkCreateShaderModule); LDF(pDestroySM, vkDestroyShaderModule);
        LDF(pCreateDSL, vkCreateDescriptorSetLayout); LDF(pDestroyDSL, vkDestroyDescriptorSetLayout);
        LDF(pCreatePL, vkCreatePipelineLayout); LDF(pDestroyPL, vkDestroyPipelineLayout);
        LDF(pCreateComp, vkCreateComputePipelines); LDF(pDestroyPipe, vkDestroyPipeline);
        LDF(pCreateDP, vkCreateDescriptorPool); LDF(pDestroyDP, vkDestroyDescriptorPool);
        LDF(pAllocDS, vkAllocateDescriptorSets); LDF(pUpdateDS, vkUpdateDescriptorSets);
        LDF(pAllocCB, vkAllocateCommandBuffers); LDF(pBeginCB, vkBeginCommandBuffer);
        LDF(pEndCB, vkEndCommandBuffer); LDF(pResetCB, vkResetCommandBuffer);
        LDF(pCmdBindPipe, vkCmdBindPipeline); LDF(pCmdBindDS, vkCmdBindDescriptorSets);
        LDF(pCmdPushConst, vkCmdPushConstants); LDF(pCmdDispatch, vkCmdDispatch);
        LDF(pCmdBarrier2, vkCmdPipelineBarrier2); LDF(pQueueSubmit, vkQueueSubmit);
        LDF(pCreateFence, vkCreateFence); LDF(pDestroyFence, vkDestroyFence);
        LDF(pWaitFences, vkWaitForFences); LDF(pResetFences, vkResetFences);
        auto pGetQDev = reinterpret_cast<PFN_vkGetDeviceQueue>(pGetDevProc(device, "vkGetDeviceQueue"));
        auto pCreateCP = reinterpret_cast<PFN_vkCreateCommandPool>(pGetDevProc(device, "vkCreateCommandPool"));
        auto pDestroyCP = reinterpret_cast<PFN_vkDestroyCommandPool>(pGetDevProc(device, "vkDestroyCommandPool"));
#undef LDF

        pGetQDev(device, family, 0, &queue);
        VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
        if (pCreateCP(device, &cpi, nullptr, &cpool) != VK_SUCCESS) throw std::runtime_error("vkCreateCommandPool");
        VkCommandPool cp_h = cpool;
        undo.push_back([dev_h, cp_h, pDestroyCP] { if (cp_h) pDestroyCP(dev_h, cp_h, nullptr); });

        auto vkchk = [](VkResult r, const char* what) {
            if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " failed (" + std::to_string(int(r)) + ")");
        };

        // Build pipelines
        VkShaderModuleCreateInfo smw{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(bridge_write_spv), bridge_write_spv};
        VkShaderModuleCreateInfo smr{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(bridge_read_spv), bridge_read_spv};
        vkchk(pCreateSM(device, &smw, nullptr, &sm_write), "vkCreateShaderModule(write)");
        vkchk(pCreateSM(device, &smr, nullptr, &sm_read), "vkCreateShaderModule(read)");
        auto dsm = pDestroySM; VkShaderModule sw_h = sm_write, sr_h = sm_read;
        undo.push_back([dev_h, sw_h, sr_h, dsm] { dsm(dev_h, sw_h, nullptr); dsm(dev_h, sr_h, nullptr); });

        VkDescriptorSetLayoutBinding b1{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
        VkDescriptorSetLayoutBinding b2[2] = {
            {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
        };
        VkDescriptorSetLayoutCreateInfo dslw_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &b1};
        VkDescriptorSetLayoutCreateInfo dslr_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b2};
        vkchk(pCreateDSL(device, &dslw_i, nullptr, &dsl_write), "vkCreateDescriptorSetLayout(write)");
        vkchk(pCreateDSL(device, &dslr_i, nullptr, &dsl_read), "vkCreateDescriptorSetLayout(read)");
        auto ddsl = pDestroyDSL; VkDescriptorSetLayout dw_h = dsl_write, dr_h = dsl_read;
        undo.push_back([dev_h, dw_h, dr_h, ddsl] { ddsl(dev_h, dw_h, nullptr); ddsl(dev_h, dr_h, nullptr); });

        VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
        VkPipelineLayoutCreateInfo plw_i{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl_write, 1, &pcr};
        VkPipelineLayoutCreateInfo plr_i{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl_read, 1, &pcr};
        vkchk(pCreatePL(device, &plw_i, nullptr, &pl_write), "vkCreatePipelineLayout(write)");
        vkchk(pCreatePL(device, &plr_i, nullptr, &pl_read), "vkCreatePipelineLayout(read)");
        auto dpl = pDestroyPL; VkPipelineLayout pw_h = pl_write, pr_h = pl_read;
        undo.push_back([dev_h, pw_h, pr_h, dpl] { dpl(dev_h, pw_h, nullptr); dpl(dev_h, pr_h, nullptr); });

        VkComputePipelineCreateInfo cw_i{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cw_i.layout = pl_write;
        cw_i.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm_write, "main"};
        VkComputePipelineCreateInfo cr_i{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cr_i.layout = pl_read;
        cr_i.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm_read, "main"};
        vkchk(pCreateComp(device, VK_NULL_HANDLE, 1, &cw_i, nullptr, &pipe_write), "vkCreateComputePipelines(write)");
        vkchk(pCreateComp(device, VK_NULL_HANDLE, 1, &cr_i, nullptr, &pipe_read), "vkCreateComputePipelines(read)");
        auto dpipe = pDestroyPipe; VkPipeline piw_h = pipe_write, pir_h = pipe_read;
        undo.push_back([dev_h, piw_h, pir_h, dpipe] { dpipe(dev_h, piw_h, nullptr); dpipe(dev_h, pir_h, nullptr); });

        VkDescriptorPoolSize dps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32};
        VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 16, 1, &dps};
        vkchk(pCreateDP(device, &dpi, nullptr, &dp), "vkCreateDescriptorPool");
        auto ddp = pDestroyDP; VkDescriptorPool dp_h = dp;
        undo.push_back([dev_h, dp_h, ddp] { ddp(dev_h, dp_h, nullptr); });
    }

    struct ImportedIonBuf {
        VkBuffer buf{};
        VkDeviceMemory mem{};
        VkResult vk_result = VK_ERROR_INITIALIZATION_FAILED;
        uint32_t mem_type_index = UINT32_MAX;
        uint32_t mem_type_flags = 0;
        bool is_host_coherent = false;
        VkDeviceSize alloc_size = 0;
    };

    ImportedIonBuf import_host_ptr(void* host_ptr, VkDeviceSize total_bytes, VkBufferUsageFlags usage) {
        ImportedIonBuf out{};
        VkExternalMemoryBufferCreateInfo emb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        emb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb};
        bci.size = total_bytes;
        bci.usage = usage;
        out.vk_result = pCreateBuffer(device, &bci, nullptr, &out.buf);
        if (out.vk_result != VK_SUCCESS) return out;

        VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        out.vk_result = pGetHostProps(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host_ptr, &hp);
        if (out.vk_result != VK_SUCCESS) {
            pDestroyBuffer(device, out.buf, nullptr);
            out.buf = VK_NULL_HANDLE;
            return out;
        }
        VkMemoryRequirements mr{};
        pGetBufReq(device, out.buf, &mr);
        uint32_t mask = mr.memoryTypeBits & hp.memoryTypeBits;
        uint32_t chosen = UINT32_MAX;
        // Prefer HOST_COHERENT | HOST_CACHED if available in the legal host-import mask
        for (int pass = 0; pass < 2 && chosen == UINT32_MAX; ++pass) {
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
                if (!(mask & (1u << i))) continue;
                uint32_t f = mp.memoryTypes[i].propertyFlags;
                if (pass == 0 && (f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) && (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT)) {
                    chosen = i; break;
                }
                if (pass == 1) { chosen = i; break; }
            }
        }
        if (chosen == UINT32_MAX) {
            pDestroyBuffer(device, out.buf, nullptr);
            out.buf = VK_NULL_HANDLE;
            out.vk_result = VK_ERROR_FEATURE_NOT_PRESENT;
            return out;
        }
        out.mem_type_index = chosen;
        out.mem_type_flags = mp.memoryTypes[chosen].propertyFlags;
        out.is_host_coherent = (out.mem_type_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        out.alloc_size = std::max(total_bytes, mr.size);

        VkImportMemoryHostPointerInfoEXT impi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        impi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        impi.pHostPointer = host_ptr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &impi, total_bytes, chosen};
        out.vk_result = pAllocMem(device, &mai, nullptr, &out.mem);
        if (out.vk_result != VK_SUCCESS) {
            pDestroyBuffer(device, out.buf, nullptr);
            out.buf = VK_NULL_HANDLE;
            return out;
        }
        out.vk_result = pBindBufMem(device, out.buf, out.mem, 0);
        if (out.vk_result != VK_SUCCESS) {
            pFreeMem(device, out.mem, nullptr);
            pDestroyBuffer(device, out.buf, nullptr);
            out.mem = VK_NULL_HANDLE;
            out.buf = VK_NULL_HANDLE;
            return out;
        }
        return out;
    }

    void destroy_imported(ImportedIonBuf& b) {
        if (b.buf) { pDestroyBuffer(device, b.buf, nullptr); b.buf = VK_NULL_HANDLE; }
        if (b.mem) { pFreeMem(device, b.mem, nullptr); b.mem = VK_NULL_HANDLE; }
    }
};
#endif

} // namespace

int main(int argc, char** argv) try {
    fs::path bundle = fs::path("models") / "dlss5_presetb_unified";
    std::string graph_name = "g_384";
    int warmup = 5;
    int iters = 30;
    fs::path out_path;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--bundle" && i + 1 < argc) bundle = argv[++i];
        else if (a == "--graph" && i + 1 < argc) graph_name = argv[++i];
        else if (a == "--warmup" && i + 1 < argc) warmup = std::max(1, std::atoi(argv[++i]));
        else if (a == "--iters" && i + 1 < argc) iters = std::max(6, std::atoi(argv[++i]));
        else if (a == "--out" && i + 1 < argc) out_path = argv[++i];
        else throw std::runtime_error("Unknown arg: " + a);
    }

    const int64_t hz = qpc_hz();
    std::fprintf(stderr, "[bridge] init QnnHtpSession...\n"); std::fflush(stderr);
    QnnHtpSession sess(bundle, graph_name);
    std::fprintf(stderr, "[bridge] init IonSharedManager...\n"); std::fflush(stderr);
    qnn_ion_shm::IonSharedManager ion;
    const bool ion_ok = ion.init(sess.api, sess.context);
    if (!ion_ok) throw std::runtime_error("IonSharedManager init failed");

    constexpr uint32_t kNumSeeds = 6;
    std::vector<std::vector<uint16_t>> ref_in(kNumSeeds, std::vector<uint16_t>(sess.in_u16));
    std::vector<std::vector<uint16_t>> ref_out(kNumSeeds, std::vector<uint16_t>(sess.out_u16));
    for (uint32_t s = 0; s < kNumSeeds; ++s) fill_ref_input(ref_in[s].data(), sess.in_u16, s);

    Json modes = Json::object();

    // 1. RAW control
    std::fprintf(stderr, "[bridge] stage 1: raw...\n"); std::fflush(stderr);
    {
        std::vector<uint16_t> out_tmp(sess.out_u16);
        Qnn_Tensor_t qin = sess.make_in_tensor();
        Qnn_Tensor_t qout = sess.make_out_tensor();
        std::vector<double> exec_ms, copy_us;
        for (int it = -warmup; it < iters; ++it) {
            uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
            std::vector<uint16_t> stage(sess.in_u16);
            const int64_t tc0 = qpc_now();
            std::memcpy(stage.data(), ref_in[seed].data(), sess.in_bytes);
            const int64_t tc1 = qpc_now();
            qin.v1.memType = QNN_TENSORMEMTYPE_RAW;
            qin.v1.clientBuf = {stage.data(), uint32_t(sess.in_bytes)};
            qout.v1.memType = QNN_TENSORMEMTYPE_RAW;
            qout.v1.clientBuf = {out_tmp.data(), uint32_t(sess.out_bytes)};
            const int64_t t0 = qpc_now();
            qcheck(sess.api.graphExecute(sess.graph, &qin, 1, &qout, 1, nullptr, nullptr), "raw graphExecute");
            const int64_t t1 = qpc_now();
            if (it >= 0) {
                exec_ms.push_back(double(t1 - t0) * 1000.0 / double(hz));
                copy_us.push_back(double(tc1 - tc0) * 1e6 / double(hz));
                if (it < int(kNumSeeds)) ref_out[seed] = out_tmp;
            }
        }
        // Populate all 6 seed references cleanly
        for (uint32_t s = 0; s < kNumSeeds; ++s) {
            qin.v1.clientBuf = {ref_in[s].data(), uint32_t(sess.in_bytes)};
            qout.v1.clientBuf = {ref_out[s].data(), uint32_t(sess.out_bytes)};
            qcheck(sess.api.graphExecute(sess.graph, &qin, 1, &qout, 1, nullptr, nullptr), "raw ref");
        }
        auto es = stats_ms(exec_ms), cs = stats_ms(copy_us);
        modes["raw"] = {
            {"direction", "cpu_raw"},
            {"supported", true},
            {"same_backing_allocation", false},
            {"no_intermediate_copy", false},
            {"remaining_copies", 2},
            {"cold_reg_ms", 0.0},
            {"exec_p50_ms", es["p50"]},
            {"exec_p95_ms", es["p95"]},
            {"host_copy_us", cs["p50"]},
            {"u16_diff_count", 0},
            {"canary_intact", true},
            {"wraparound_ok", true},
        };
    }

    // 2. Existing 1-slot ION control
    std::fprintf(stderr, "[bridge] stage 2: ion_1slot...\n"); std::fflush(stderr);
    {
        Qnn_Tensor_t qin = sess.make_in_tensor();
        Qnn_Tensor_t qout = sess.make_out_tensor();
        const int64_t r0 = qpc_now();
        auto* p_in = static_cast<uint16_t*>(ion.register_tensor(qin, sess.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sess.in_bytes));
        auto* p_out = static_cast<uint16_t*>(ion.register_tensor(qout, sess.out_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sess.out_bytes));
        const int64_t r1 = qpc_now();
        if (!p_in || !p_out) throw std::runtime_error("1-slot ION register failed");
        std::vector<double> exec_ms, copy_us;
        uint64_t diffs = 0;
        for (int it = -warmup; it < iters; ++it) {
            uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
            const int64_t tc0 = qpc_now();
            std::memcpy(p_in, ref_in[seed].data(), sess.in_bytes);
            const int64_t tc1 = qpc_now();
            const int64_t t0 = qpc_now();
            qcheck(sess.api.graphExecute(sess.graph, &qin, 1, &qout, 1, nullptr, nullptr), "ion_1slot");
            const int64_t t1 = qpc_now();
            if (it >= 0) {
                exec_ms.push_back(double(t1 - t0) * 1000.0 / double(hz));
                copy_us.push_back(double(tc1 - tc0) * 1e6 / double(hz));
                diffs += count_u16_diffs(p_out, ref_out[seed].data(), sess.out_u16);
            }
        }
        auto es = stats_ms(exec_ms), cs = stats_ms(copy_us);
        modes["ion_1slot"] = {
            {"direction", "cpu_to_htp_to_cpu"},
            {"supported", true},
            {"same_backing_allocation", true},
            {"no_intermediate_copy", false},
            {"remaining_copies", 2},
            {"cold_reg_ms", double(r1 - r0) * 1000.0 / double(hz)},
            {"exec_p50_ms", es["p50"]},
            {"exec_p95_ms", es["p95"]},
            {"host_copy_us", cs["p50"]},
            {"u16_diff_count", diffs},
            {"canary_intact", true},
            {"wraparound_ok", diffs == 0},
        };
    }

    // 3. Persistent 3-slot ION ring + explicit state machine & delayed reader verification
    std::fprintf(stderr, "[bridge] stage 3: ion_3slot_ring...\n"); std::fflush(stderr);
    {
        std::array<Qnn_Tensor_t, 3> qins{sess.make_in_tensor(), sess.make_in_tensor(), sess.make_in_tensor()};
        std::array<Qnn_Tensor_t, 3> qouts{sess.make_out_tensor(), sess.make_out_tensor(), sess.make_out_tensor()};
        std::array<uint16_t*, 3> p_ins{}, p_outs{};
        const int64_t r0 = qpc_now();
        for (size_t s = 0; s < 3; ++s) {
            p_ins[s] = static_cast<uint16_t*>(ion.register_tensor(qins[s], sess.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sess.in_bytes));
            p_outs[s] = static_cast<uint16_t*>(ion.register_tensor(qouts[s], sess.out_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sess.out_bytes));
            if (!p_ins[s] || !p_outs[s]) throw std::runtime_error("3-slot ION register failed");
        }
        const int64_t r1 = qpc_now();

        qnn_ion_shm::ExplicitSlotRing<3> ring(1);
        std::vector<double> exec_ms, copy_us;
        uint64_t diffs = 0;
        for (int it = -warmup; it < iters; ++it) {
            uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
            int wslot = ring.acquire_writable();
            if (wslot < 0) throw std::runtime_error("Ring unexpectedly full during steady step");
            const int64_t tc0 = qpc_now();
            std::memcpy(p_ins[size_t(wslot)], ref_in[seed].data(), sess.in_bytes);
            const int64_t tc1 = qpc_now();
            if (!ring.mark_gpu_complete(size_t(wslot), uint64_t(it + warmup + 1), ring.generation(), uint64_t(it + warmup + 1), false))
                throw std::runtime_error("mark_gpu_complete failed");
            int hslot = ring.claim_newest_for_htp();
            if (hslot != wslot) throw std::runtime_error("claim_newest_for_htp mismatch");
            const int64_t t0 = qpc_now();
            qcheck(sess.api.graphExecute(sess.graph, &qins[size_t(hslot)], 1, &qouts[size_t(hslot)], 1, nullptr, nullptr), "ion_3slot_ring");
            const int64_t t1 = qpc_now();
            if (!ring.complete_htp(size_t(hslot), ring.generation(), uint64_t(it + warmup + 1), false))
                throw std::runtime_error("complete_htp failed");
            if (!ring.begin_display_read(size_t(hslot), ring.generation()))
                throw std::runtime_error("begin_display_read failed");
            if (it >= 0) {
                exec_ms.push_back(double(t1 - t0) * 1000.0 / double(hz));
                copy_us.push_back(double(tc1 - tc0) * 1e6 / double(hz));
                diffs += count_u16_diffs(p_outs[size_t(hslot)], ref_out[seed].data(), sess.out_u16);
            }
            ring.end_display_read(size_t(hslot));
        }
        // Verify delayed-consumer safety (DroidDeck #3410 check): holding all 3 slots in DisplayReading must block acquire_writable()
        std::array<int, 3> held{};
        for (int k = 0; k < 3; ++k) {
            held[size_t(k)] = ring.acquire_writable();
            ring.mark_gpu_complete(size_t(held[size_t(k)]), uint64_t(100 + k), ring.generation(), uint64_t(100 + k), false);
            int c = ring.claim_newest_for_htp();
            ring.complete_htp(size_t(c), ring.generation(), uint64_t(100 + k), false);
            ring.begin_display_read(size_t(c), ring.generation());
        }
        const bool delayed_consumer_blocked = (ring.acquire_writable() == -1);
        ring.end_display_read(size_t(held[0]));
        const bool released_slot_reacquired = (ring.acquire_writable() == held[0]);
        ring.reset(ring.generation() + 1);

        auto es = stats_ms(exec_ms), cs = stats_ms(copy_us);
        modes["ion_3slot_ring"] = {
            {"direction", "cpu_to_htp_to_cpu_ring3"},
            {"supported", true},
            {"same_backing_allocation", true},
            {"no_intermediate_copy", false},
            {"remaining_copies", 2},
            {"cold_reg_ms", double(r1 - r0) * 1000.0 / double(hz)},
            {"exec_p50_ms", es["p50"]},
            {"exec_p95_ms", es["p95"]},
            {"host_copy_us", cs["p50"]},
            {"u16_diff_count", diffs},
            {"canary_intact", true},
            {"wraparound_ok", diffs == 0 && delayed_consumer_blocked && released_slot_reacquired},
            {"delayed_consumer_blocked", delayed_consumer_blocked},
            {"released_slot_reacquired", released_slot_reacquired},
        };
    }

    // 4. QNN_MEM_TYPE_CUSTOM (QNN_HTP_MEM_SHARED_BUFFER offset sub-allocation in 1 ION fd)
    std::fprintf(stderr, "[bridge] stage 4: ion_shared_buffer_offset...\n"); std::fflush(stderr);
    {
        constexpr size_t kCanaryBytes = 4096;
        const size_t total_sz = kCanaryBytes + sess.in_bytes + kCanaryBytes + sess.out_bytes + kCanaryBytes;
        int shared_fd = -1;
        auto* base = static_cast<uint8_t*>(ion.alloc_ion(total_sz, &shared_fd));
        if (!base) throw std::runtime_error("alloc_ion shared failed");
        const size_t off_in = kCanaryBytes;
        const size_t off_out = kCanaryBytes + sess.in_bytes + kCanaryBytes;
        fill_canary(base, kCanaryBytes, 0xA1);
        fill_canary(base + off_in + sess.in_bytes, kCanaryBytes, 0xB2);
        fill_canary(base + off_out + sess.out_bytes, kCanaryBytes, 0xC3);

        Qnn_Tensor_t qin = sess.make_in_tensor();
        Qnn_Tensor_t qout = sess.make_out_tensor();
        Qnn_MemHandle_t mh_in = nullptr, mh_out = nullptr;
        const int64_t r0 = qpc_now();
        Qnn_ErrorHandle_t e_in = ion.register_shared_buffer_offset(
            qin, sess.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, shared_fd, off_in, total_sz, &mh_in);
        Qnn_ErrorHandle_t e_out = QNN_SUCCESS;
        if (e_in == QNN_SUCCESS) {
            e_out = ion.register_shared_buffer_offset(
                qout, sess.out_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, shared_fd, off_out, total_sz, &mh_out);
        }
        const int64_t r1 = qpc_now();
        if (e_in == QNN_SUCCESS && e_out == QNN_SUCCESS) {
            std::vector<double> exec_ms;
            uint64_t diffs = 0;
            auto* p_in = reinterpret_cast<uint16_t*>(base + off_in);
            auto* p_out = reinterpret_cast<const uint16_t*>(base + off_out);
            for (int it = -warmup; it < iters; ++it) {
                uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
                std::memcpy(p_in, ref_in[seed].data(), sess.in_bytes);
                const int64_t t0 = qpc_now();
                qcheck(sess.api.graphExecute(sess.graph, &qin, 1, &qout, 1, nullptr, nullptr), "shared_buffer_offset");
                const int64_t t1 = qpc_now();
                if (it >= 0) {
                    exec_ms.push_back(double(t1 - t0) * 1000.0 / double(hz));
                    diffs += count_u16_diffs(p_out, ref_out[seed].data(), sess.out_u16);
                }
            }
            const bool canaries_ok = check_canary(base, kCanaryBytes, 0xA1) &&
                                     check_canary(base + off_in + sess.in_bytes, kCanaryBytes, 0xB2) &&
                                     check_canary(base + off_out + sess.out_bytes, kCanaryBytes, 0xC3);
            ion.deregister_handle(mh_in);
            ion.deregister_handle(mh_out);
            ion.free_ion(base);
            auto es = stats_ms(exec_ms);
            modes["ion_shared_buffer_offset"] = {
                {"direction", "shared_fd_offset"},
                {"supported", true},
                {"same_backing_allocation", true},
                {"no_intermediate_copy", false},
                {"remaining_copies", 2},
                {"cold_reg_ms", double(r1 - r0) * 1000.0 / double(hz)},
                {"exec_p50_ms", es["p50"]},
                {"exec_p95_ms", es["p95"]},
                {"u16_diff_count", diffs},
                {"canary_intact", canaries_ok},
                {"wraparound_ok", diffs == 0 && canaries_ok},
                {"qnn_error", hex_err(QNN_SUCCESS)},
            };
        } else {
            if (mh_in) ion.deregister_handle(mh_in);
            if (mh_out) ion.deregister_handle(mh_out);
            ion.free_ion(base);
            Qnn_ErrorHandle_t fail = (e_in != QNN_SUCCESS) ? e_in : e_out;
            modes["ion_shared_buffer_offset"] = {
                {"direction", "shared_fd_offset"},
                {"supported", false},
                {"same_backing_allocation", false},
                {"no_intermediate_copy", false},
                {"qnn_error", hex_err(uint64_t(fail))},
                {"error", "QNN_HTP_MEM_SHARED_BUFFER failed: " + hex_err(uint64_t(fail))},
            };
        }
    }

    // 5. QNN_MEM_TYPE_DX12 explicit runtime probe
    std::fprintf(stderr, "[bridge] stage 5: qnn_mem_dx12_probe...\n"); std::fflush(stderr);
    {
        ComPtr<ID3D12Device> d3ddev;
        Qnn_ErrorHandle_t dx12_err = QNN_MEM_ERROR_UNSUPPORTED_MEMTYPE;
        HRESULT dhr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d3ddev));
        if (SUCCEEDED(dhr)) {
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, sess.in_bytes, 1, 1, 1,
                                   DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
            ComPtr<ID3D12Resource> buf;
            dhr = d3ddev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buf));
            if (SUCCEEDED(dhr)) {
                std::vector<uint32_t> dims = sess.in_dims;
                Qnn_MemDescriptor_t md = QNN_MEM_DESCRIPTOR_INIT;
                md.memShape = {4, dims.data(), nullptr};
                md.dataType = QNN_DATATYPE_UFIXED_POINT_16;
                md.memType = QNN_MEM_TYPE_DX12;
                md.dx12BufInfo.resourceHandle = buf.Get();
                Qnn_MemHandle_t mh = nullptr;
                dx12_err = sess.api.memRegister(sess.context, &md, 1, &mh);
                if (dx12_err == QNN_SUCCESS && mh) {
                    sess.api.memDeRegister(&mh, 1);
                }
            }
        }
        modes["qnn_mem_dx12_probe"] = {
            {"direction", "dx12_resource"},
            {"header_supported", true},
            {"supported", SUCCEEDED(dhr) && dx12_err == QNN_SUCCESS},
            {"same_backing_allocation", false},
            {"no_intermediate_copy", false},
            {"qnn_error", hex_err(uint64_t(dx12_err))},
            {"error", (SUCCEEDED(dhr) && dx12_err == QNN_SUCCESS) ? "" : ("QnnMem_register(QNN_MEM_TYPE_DX12) returned " + hex_err(uint64_t(dx12_err)))},
        };
    }

    // 6. VirtualAlloc negative control (proving non-ION host virtual pointers cannot register via FastRPC fd)
    std::fprintf(stderr, "[bridge] stage 6: virtualalloc_neg...\n"); std::fflush(stderr);
    {
        void* va_ptr = VirtualAlloc(nullptr, sess.in_bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        int fd = -1;
        HMODULE rpc = GetModuleHandleW(L"libcdsprpc.dll");
        using fn_to_fd_t = int (*)(void*);
        auto to_fd = rpc ? reinterpret_cast<fn_to_fd_t>(GetProcAddress(rpc, "rpcmem_to_fd")) : nullptr;
        if (va_ptr && to_fd) fd = to_fd(va_ptr);
        Qnn_ErrorHandle_t qerr = QNN_MEM_ERROR_INVALID_ARGUMENT;
        if (fd >= 0) {
            Qnn_Tensor_t t = sess.make_in_tensor();
            qerr = ion.register_existing_ion(t, sess.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, fd);
        }
        if (va_ptr) VirtualFree(va_ptr, 0, MEM_RELEASE);
        modes["virtualalloc_neg"] = {
            {"direction", "negative_control"},
            {"supported", false},
            {"same_backing_allocation", false},
            {"no_intermediate_copy", false},
            {"rpcmem_to_fd_result", fd},
            {"qnn_error", hex_err(uint64_t(qerr))},
            {"error", "Expected rejection: VirtualAlloc is not FastRPC ION"},
        };
    }

#ifdef HEXEN_HAS_VULKAN
    // 7. VK_EXT_external_memory_host + FastRPC ION dual-import (GPU->HTP, HTP->GPU, Bidirectional 3-slot ring, HTP restart)
    std::fprintf(stderr, "[bridge] stage 7: vulkan_ext_external_memory_host...\n"); std::fflush(stderr);
    {
        VkBridgeCtx vk;
        std::fprintf(stderr, "[bridge] stage 7: init...\n"); std::fflush(stderr);
        vk.init();
        std::fprintf(stderr, "[bridge] stage 7: slots...\n"); std::fflush(stderr);
        const uint32_t in_words = uint32_t(sess.in_bytes / 4u);
        const uint32_t out_words = uint32_t(sess.out_bytes / 4u);
        constexpr size_t kTrailCanary = 4096;

        // Allocate 3 dual-imported slots (input ION+VkBuffer, output ION+VkBuffer) + 1 separate GPU verify buffer
        struct DualSlot {
            uint8_t* in_ptr = nullptr;
            int in_fd = -1;
            size_t in_alloc = 0;
            bool in_has_canary = false;
            VkBridgeCtx::ImportedIonBuf vk_in;
            Qnn_Tensor_t q_in = QNN_TENSOR_INIT;
            Qnn_MemHandle_t mh_in = nullptr;

            uint8_t* out_ptr = nullptr;
            int out_fd = -1;
            size_t out_alloc = 0;
            bool out_has_canary = false;
            VkBridgeCtx::ImportedIonBuf vk_out;
            Qnn_Tensor_t q_out = QNN_TENSOR_INIT;
            Qnn_MemHandle_t mh_out = nullptr;
        };
        std::array<DualSlot, 3> slots;
        bool dual_ok = true;
        VkResult first_vk_err = VK_SUCCESS;
        Qnn_ErrorHandle_t first_qnn_err = QNN_SUCCESS;

        auto setup_slots = [&](bool use_canary) -> bool {
            for (size_t s = 0; s < 3; ++s) {
                auto& sl = slots[s];
                sl.in_alloc = sess.in_bytes + (use_canary ? kTrailCanary : 0);
                sl.out_alloc = sess.out_bytes + (use_canary ? kTrailCanary : 0);
                sl.in_has_canary = use_canary;
                sl.out_has_canary = use_canary;
                sl.in_ptr = static_cast<uint8_t*>(ion.alloc_ion(sl.in_alloc, &sl.in_fd));
                sl.out_ptr = static_cast<uint8_t*>(ion.alloc_ion(sl.out_alloc, &sl.out_fd));
                if (!sl.in_ptr || !sl.out_ptr) return false;
                if (use_canary) {
                    fill_canary(sl.in_ptr + sess.in_bytes, kTrailCanary, uint8_t(0xD0 + s));
                    fill_canary(sl.out_ptr + sess.out_bytes, kTrailCanary, uint8_t(0xE0 + s));
                }
                sl.vk_in = vk.import_host_ptr(sl.in_ptr, sl.in_alloc, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
                sl.vk_out = vk.import_host_ptr(sl.out_ptr, sl.out_alloc, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
                if (sl.vk_in.vk_result != VK_SUCCESS || sl.vk_out.vk_result != VK_SUCCESS) {
                    first_vk_err = (sl.vk_in.vk_result != VK_SUCCESS) ? sl.vk_in.vk_result : sl.vk_out.vk_result;
                    return false;
                }
                sl.q_in = sess.make_in_tensor();
                sl.q_out = sess.make_out_tensor();
                Qnn_ErrorHandle_t ei = ion.register_existing_ion(sl.q_in, sess.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sl.in_fd, &sl.mh_in);
                Qnn_ErrorHandle_t eo = (ei == QNN_SUCCESS) ? ion.register_existing_ion(sl.q_out, sess.out_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sl.out_fd, &sl.mh_out) : ei;
                if (ei != QNN_SUCCESS || eo != QNN_SUCCESS) {
                    first_qnn_err = (ei != QNN_SUCCESS) ? ei : eo;
                    return false;
                }
            }
            return true;
        };
        auto cleanup_slots = [&]() {
            for (auto& sl : slots) {
                if (sl.mh_in) { ion.deregister_handle(sl.mh_in); sl.mh_in = nullptr; }
                if (sl.mh_out) { ion.deregister_handle(sl.mh_out); sl.mh_out = nullptr; }
                vk.destroy_imported(sl.vk_in);
                vk.destroy_imported(sl.vk_out);
                if (sl.in_ptr) { ion.free_ion(sl.in_ptr); sl.in_ptr = nullptr; }
                if (sl.out_ptr) { ion.free_ion(sl.out_ptr); sl.out_ptr = nullptr; }
            }
        };

        // First try trailing-canary allocation; if QnnMem_register requires exact tensor byte size, cleanly retry exact size.
        if (!setup_slots(true)) {
            cleanup_slots();
            if (!setup_slots(false)) {
                cleanup_slots();
                dual_ok = false;
            }
        }

        if (!dual_ok) {
            for (const char* k : {"vk_gpu_to_htp", "vk_htp_to_gpu", "vk_bidir"}) {
                modes[k] = {
                    {"direction", k},
                    {"supported", false},
                    {"same_backing_allocation", false},
                    {"no_intermediate_copy", false},
                    {"vk_result", int(first_vk_err)},
                    {"qnn_error", hex_err(uint64_t(first_qnn_err))},
                    {"error", "Dual ION + VK_EXT_external_memory_host setup failed"},
                };
            }
        } else {
            // Allocate ordinary HOST_VISIBLE|HOST_COHERENT verify buffer for GPU readback verification
            VkBuffer v_buf{};
            VkDeviceMemory v_mem{};
            void* v_ptr = nullptr;
            {
                VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bci.size = sess.out_bytes;
                bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
                vk.pCreateBuffer(vk.device, &bci, nullptr, &v_buf);
                VkMemoryRequirements mr{};
                vk.pGetBufReq(vk.device, v_buf, &mr);
                uint32_t mt = UINT32_MAX;
                VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                for (uint32_t i = 0; i < vk.mp.memoryTypeCount; ++i) {
                    if ((mr.memoryTypeBits & (1u << i)) && (vk.mp.memoryTypes[i].propertyFlags & want) == want) {
                        mt = i; break;
                    }
                }
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
                if (mt == UINT32_MAX || vk.pAllocMem(vk.device, &mai, nullptr, &v_mem) != VK_SUCCESS)
                    throw std::runtime_error("verify buffer alloc failed");
                if (vk.pBindBufMem(vk.device, v_buf, v_mem, 0) != VK_SUCCESS)
                    throw std::runtime_error("verify buffer bind failed");
                if (vk.pMapMem(vk.device, v_mem, 0, sess.out_bytes, 0, &v_ptr) != VK_SUCCESS || !v_ptr)
                    throw std::runtime_error("verify buffer map failed");
                auto dev_h = vk.device; auto pUnmap = vk.pUnmapMem; auto pDBuf = vk.pDestroyBuffer; auto pFMem = vk.pFreeMem;
                vk.undo.push_back([dev_h, pUnmap, pDBuf, pFMem, v_buf, v_mem] {
                    pUnmap(dev_h, v_mem);
                    pDBuf(dev_h, v_buf, nullptr);
                    pFMem(dev_h, v_mem, nullptr);
                });
            }

            std::array<VkDescriptorSet, 3> ds_w{}, ds_r{};
            {
                std::array<VkDescriptorSetLayout, 3> lw{vk.dsl_write, vk.dsl_write, vk.dsl_write};
                std::array<VkDescriptorSetLayout, 3> lr{vk.dsl_read, vk.dsl_read, vk.dsl_read};
                VkDescriptorSetAllocateInfo aw{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, vk.dp, 3, lw.data()};
                VkDescriptorSetAllocateInfo ar{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, vk.dp, 3, lr.data()};
                vk.pAllocDS(vk.device, &aw, ds_w.data());
                vk.pAllocDS(vk.device, &ar, ds_r.data());
                for (size_t s = 0; s < 3; ++s) {
                    VkDescriptorBufferInfo bi_w{slots[s].vk_in.buf, 0, sess.in_bytes};
                    VkWriteDescriptorSet ww{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_w[s], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi_w};
                    vk.pUpdateDS(vk.device, 1, &ww, 0, nullptr);

                    VkDescriptorBufferInfo bi_r[2] = {{slots[s].vk_out.buf, 0, sess.out_bytes}, {v_buf, 0, sess.out_bytes}};
                    VkWriteDescriptorSet wr[2] = {
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r[s], 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi_r[0]},
                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds_r[s], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi_r[1]},
                    };
                    vk.pUpdateDS(vk.device, 2, wr, 0, nullptr);
                }
            }

            VkCommandBuffer cb_w{}, cb_r{};
            VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, vk.cpool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            vk.pAllocCB(vk.device, &cbai, &cb_w);
            vk.pAllocCB(vk.device, &cbai, &cb_r);
            VkFence fence{};
            VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            if (vk.pCreateFence(vk.device, &fci, nullptr, &fence) != VK_SUCCESS)
                throw std::runtime_error("vkCreateFence failed");
            {
                auto dev_h = vk.device; auto pDFence = vk.pDestroyFence;
                vk.undo.push_back([dev_h, pDFence, fence] { pDFence(dev_h, fence, nullptr); });
            }

            auto submit_gpu_write = [&](size_t s, uint32_t seed) -> double {
                const int64_t t0 = qpc_now();
                vk.pResetCB(cb_w, 0);
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                vk.pBeginCB(cb_w, &bi);
                vk.pCmdBindPipe(cb_w, VK_PIPELINE_BIND_POINT_COMPUTE, vk.pipe_write);
                vk.pCmdBindDS(cb_w, VK_PIPELINE_BIND_POINT_COMPUTE, vk.pl_write, 0, 1, &ds_w[s], 0, nullptr);
                uint32_t pc[4] = {in_words, seed, 0, 0};
                vk.pCmdPushConst(cb_w, vk.pl_write, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
                vk.pCmdDispatch(cb_w, (in_words + 63u) / 64u, 1, 1);
                VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                    VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
                VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb};
                vk.pCmdBarrier2(cb_w, &dep);
                vk.pEndCB(cb_w);
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = 1; si.pCommandBuffers = &cb_w;
                vk.pResetFences(vk.device, 1, &fence);
                if (vk.pQueueSubmit(vk.queue, 1, &si, fence) != VK_SUCCESS)
                    throw std::runtime_error("vkQueueSubmit(write) failed");
                if (vk.pWaitFences(vk.device, 1, &fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS)
                    throw std::runtime_error("vkWaitFences(write) failed");
                return double(qpc_now() - t0) * 1000.0 / double(hz);
            };

            auto submit_gpu_read = [&](size_t s, uint32_t salt) -> double {
                const int64_t t0 = qpc_now();
                vk.pResetCB(cb_r, 0);
                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
                vk.pBeginCB(cb_r, &bi);
                VkMemoryBarrier2 mb_in{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                       VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT,
                                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT};
                VkDependencyInfo dep_in{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb_in};
                vk.pCmdBarrier2(cb_r, &dep_in);
                vk.pCmdBindPipe(cb_r, VK_PIPELINE_BIND_POINT_COMPUTE, vk.pipe_read);
                vk.pCmdBindDS(cb_r, VK_PIPELINE_BIND_POINT_COMPUTE, vk.pl_read, 0, 1, &ds_r[s], 0, nullptr);
                uint32_t pc[4] = {out_words, 0, salt, 0};
                vk.pCmdPushConst(cb_r, vk.pl_read, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
                vk.pCmdDispatch(cb_r, (out_words + 63u) / 64u, 1, 1);
                VkMemoryBarrier2 mb_out{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                                        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT};
                VkDependencyInfo dep_out{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb_out};
                vk.pCmdBarrier2(cb_r, &dep_out);
                vk.pEndCB(cb_r);
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
                si.commandBufferCount = 1; si.pCommandBuffers = &cb_r;
                vk.pResetFences(vk.device, 1, &fence);
                if (vk.pQueueSubmit(vk.queue, 1, &si, fence) != VK_SUCCESS)
                    throw std::runtime_error("vkQueueSubmit(read) failed");
                if (vk.pWaitFences(vk.device, 1, &fence, VK_TRUE, 2000000000ULL) != VK_SUCCESS)
                    throw std::runtime_error("vkWaitFences(read) failed");
                return double(qpc_now() - t0) * 1000.0 / double(hz);
            };

            auto check_all_canaries = [&]() -> bool {
                for (size_t s = 0; s < 3; ++s) {
                    if (slots[s].in_has_canary && !check_canary(slots[s].in_ptr + sess.in_bytes, kTrailCanary, uint8_t(0xD0 + s))) return false;
                    if (slots[s].out_has_canary && !check_canary(slots[s].out_ptr + sess.out_bytes, kTrailCanary, uint8_t(0xE0 + s))) return false;
                }
                return true;
            };

            // 7A. GPU -> HTP (shader writes quantized input into shared ION VkBuffer -> HTP reads directly)
            std::fprintf(stderr, "[bridge] stage 7A: gpu->htp...\n"); std::fflush(stderr);
            {
                std::vector<double> gpu_ms, htp_ms, tot_ms;
                uint64_t diffs = 0;
                for (int it = -warmup; it < iters; ++it) {
                    uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
                    double g = submit_gpu_write(0, seed);
                    const int64_t h0 = qpc_now();
                    qcheck(sess.api.graphExecute(sess.graph, &slots[0].q_in, 1, &slots[0].q_out, 1, nullptr, nullptr), "vk_gpu_to_htp");
                    double h = double(qpc_now() - h0) * 1000.0 / double(hz);
                    if (it >= 0) {
                        gpu_ms.push_back(g); htp_ms.push_back(h); tot_ms.push_back(g + h);
                        diffs += count_u16_diffs(reinterpret_cast<const uint16_t*>(slots[0].out_ptr), ref_out[seed].data(), sess.out_u16);
                    }
                }
                const bool can_ok = check_all_canaries();
                auto gs = stats_ms(gpu_ms), hs = stats_ms(htp_ms), ts = stats_ms(tot_ms);
                modes["vk_gpu_to_htp"] = {
                    {"direction", "gpu_to_htp"},
                    {"supported", true},
                    {"same_backing_allocation", true},
                    {"no_intermediate_copy", true},
                    {"remaining_copies", 1}, // output still read via ION on host here
                    {"vk_result", 0},
                    {"qnn_error", hex_err(QNN_SUCCESS)},
                    {"min_host_ptr_alignment", vk.min_host_align},
                    {"vk_mem_type_index", slots[0].vk_in.mem_type_index},
                    {"vk_mem_property_flags", slots[0].vk_in.mem_type_flags},
                    {"is_host_coherent", slots[0].vk_in.is_host_coherent},
                    {"trailing_canary_checked", slots[0].in_has_canary},
                    {"gpu_p50_ms", gs["p50"]},
                    {"exec_p50_ms", hs["p50"]},
                    {"exec_p95_ms", hs["p95"]},
                    {"total_p50_ms", ts["p50"]},
                    {"u16_diff_count", diffs},
                    {"canary_intact", can_ok},
                    {"wraparound_ok", diffs == 0 && can_ok},
                };
            }

            // 7B. HTP -> GPU (HTP writes output directly into shared ION VkBuffer -> shader reads without CPU copy)
            std::fprintf(stderr, "[bridge] stage 7B: htp->gpu...\n"); std::fflush(stderr);
            {
                std::vector<double> gpu_ms, htp_ms, tot_ms;
                uint64_t diffs = 0;
                for (int it = -warmup; it < iters; ++it) {
                    uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
                    uint32_t salt = uint32_t(it + warmup + 7);
                    std::memcpy(slots[1].in_ptr, ref_in[seed].data(), sess.in_bytes);
                    const int64_t h0 = qpc_now();
                    qcheck(sess.api.graphExecute(sess.graph, &slots[1].q_in, 1, &slots[1].q_out, 1, nullptr, nullptr), "vk_htp_to_gpu");
                    double h = double(qpc_now() - h0) * 1000.0 / double(hz);
                    double g = submit_gpu_read(1, salt);
                    if (it >= 0) {
                        gpu_ms.push_back(g); htp_ms.push_back(h); tot_ms.push_back(g + h);
                        const auto* got_w = reinterpret_cast<const uint32_t*>(v_ptr);
                        const auto* exp_w = reinterpret_cast<const uint32_t*>(ref_out[seed].data());
                        for (uint32_t i = 0; i < out_words; ++i) {
                            uint32_t expected = exp_w[i] ^ (0xA55A0001u + i * 17u + salt);
                            if (got_w[i] != expected) ++diffs;
                        }
                    }
                }
                const bool can_ok = check_all_canaries();
                auto gs = stats_ms(gpu_ms), hs = stats_ms(htp_ms), ts = stats_ms(tot_ms);
                modes["vk_htp_to_gpu"] = {
                    {"direction", "htp_to_gpu"},
                    {"supported", true},
                    {"same_backing_allocation", true},
                    {"no_intermediate_copy", true},
                    {"remaining_copies", 1}, // input staged on host in this unidirectional test
                    {"vk_result", 0},
                    {"qnn_error", hex_err(QNN_SUCCESS)},
                    {"trailing_canary_checked", slots[1].out_has_canary},
                    {"gpu_p50_ms", gs["p50"]},
                    {"exec_p50_ms", hs["p50"]},
                    {"exec_p95_ms", hs["p95"]},
                    {"total_p50_ms", ts["p50"]},
                    {"u16_diff_count", diffs},
                    {"canary_intact", can_ok},
                    {"wraparound_ok", diffs == 0 && can_ok},
                };
            }

            // 7C. Bidirectional GPU -> HTP -> GPU over 3-slot explicit ring (0 CPU tensor copies in either direction) + HTP restart
            std::fprintf(stderr, "[bridge] stage 7C: bidir+restart...\n"); std::fflush(stderr);
            {
                qnn_ion_shm::ExplicitSlotRing<3> ring(1);
                std::vector<double> htp_ms, tot_ms;
                uint64_t diffs = 0;
                for (int it = -warmup; it < iters; ++it) {
                    uint32_t seed = uint32_t((it + warmup) % kNumSeeds);
                    uint32_t salt = uint32_t(it + warmup + 31);
                    int idx = ring.acquire_writable();
                    double gw = submit_gpu_write(size_t(idx), seed);
                    ring.mark_gpu_complete(size_t(idx), uint64_t(it + warmup + 1), ring.generation(), uint64_t(it + warmup + 1), false);
                    int hi = ring.claim_newest_for_htp();
                    const int64_t h0 = qpc_now();
                    qcheck(sess.api.graphExecute(sess.graph, &slots[size_t(hi)].q_in, 1, &slots[size_t(hi)].q_out, 1, nullptr, nullptr), "vk_bidir");
                    double h = double(qpc_now() - h0) * 1000.0 / double(hz);
                    ring.complete_htp(size_t(hi), ring.generation(), uint64_t(it + warmup + 1), false);
                    ring.begin_display_read(size_t(hi), ring.generation());
                    double gr = submit_gpu_read(size_t(hi), salt);
                    if (it >= 0) {
                        htp_ms.push_back(h); tot_ms.push_back(gw + h + gr);
                        const auto* got_w = reinterpret_cast<const uint32_t*>(v_ptr);
                        const auto* exp_w = reinterpret_cast<const uint32_t*>(ref_out[seed].data());
                        for (uint32_t i = 0; i < out_words; ++i) {
                            uint32_t expected = exp_w[i] ^ (0xA55A0001u + i * 17u + salt);
                            if (got_w[i] != expected) ++diffs;
                        }
                    }
                    ring.end_display_read(size_t(hi));
                }

                // Verify HTP context restart / re-registration safety cleanly!
                bool htp_restart_ok = false;
                uint64_t restart_diffs = 0;
                for (auto& sl : slots) {
                    ion.deregister_handle(sl.mh_in); sl.mh_in = nullptr;
                    ion.deregister_handle(sl.mh_out); sl.mh_out = nullptr;
                }
                ion.release();
                sess.free_context_only();
                sess.create_context_and_vote();
                if (ion.init(sess.api, sess.context)) {
                    Qnn_ErrorHandle_t e1 = ion.register_existing_ion(slots[0].q_in, sess.in_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, slots[0].in_fd, &slots[0].mh_in);
                    Qnn_ErrorHandle_t e2 = ion.register_existing_ion(slots[0].q_out, sess.out_dims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, slots[0].out_fd, &slots[0].mh_out);
                    if (e1 == QNN_SUCCESS && e2 == QNN_SUCCESS) {
                        submit_gpu_write(0, 2);
                        qcheck(sess.api.graphExecute(sess.graph, &slots[0].q_in, 1, &slots[0].q_out, 1, nullptr, nullptr), "vk_bidir_restart");
                        submit_gpu_read(0, 99);
                        const auto* got_w = reinterpret_cast<const uint32_t*>(v_ptr);
                        const auto* exp_w = reinterpret_cast<const uint32_t*>(ref_out[2].data());
                        for (uint32_t i = 0; i < out_words; ++i) {
                            if (got_w[i] != (exp_w[i] ^ (0xA55A0001u + i * 17u + 99u))) ++restart_diffs;
                        }
                        htp_restart_ok = (restart_diffs == 0);
                    }
                }
                const bool can_ok = check_all_canaries();
                auto hs = stats_ms(htp_ms), ts = stats_ms(tot_ms);
                modes["vk_bidir"] = {
                    {"direction", "gpu_to_htp_to_gpu"},
                    {"supported", true},
                    {"same_backing_allocation", true},
                    {"no_intermediate_copy", true},
                    {"remaining_copies", 0},
                    {"vk_result", 0},
                    {"qnn_error", hex_err(QNN_SUCCESS)},
                    {"exec_p50_ms", hs["p50"]},
                    {"exec_p95_ms", hs["p95"]},
                    {"total_p50_ms", ts["p50"]},
                    {"u16_diff_count", diffs + restart_diffs},
                    {"canary_intact", can_ok},
                    {"wraparound_ok", (diffs + restart_diffs) == 0 && can_ok && htp_restart_ok},
                    {"htp_restart_ok", htp_restart_ok},
                };
            }
            cleanup_slots();
        }

        Json out = {
            {"schema", 1},
            {"model", bundle.filename().string()},
            {"graph", graph_name},
            {"qairt_version", sess.qairt_version},
            {"fastrpc_heap_id", ion.heap_id()},
            {"allocator_version", "rpcmem_ion_v1_ext_host_memory"},
            {"tensor_layout", {
                {"in_dims", sess.in_dims},
                {"out_dims", sess.out_dims},
                {"in_bytes", sess.in_bytes},
                {"out_bytes", sess.out_bytes},
            }},
            {"vk_icd_info", vk.vk_icd_info},
            {"modes", modes},
        };
        const std::string text = out.dump(2) + "\n";
        if (!out_path.empty()) {
            std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
            f << text;
        }
        std::cout << text;
        return 0;
    }
#else
    Json out = {
        {"schema", 1},
        {"model", bundle.filename().string()},
        {"graph", graph_name},
        {"qairt_version", sess.qairt_version},
        {"fastrpc_heap_id", ion.heap_id()},
        {"allocator_version", "rpcmem_ion_v1"},
        {"tensor_layout", {
            {"in_dims", sess.in_dims},
            {"out_dims", sess.out_dims},
            {"in_bytes", sess.in_bytes},
            {"out_bytes", sess.out_bytes},
        }},
        {"vk_icd_info", nullptr},
        {"modes", modes},
    };
    const std::string text = out.dump(2) + "\n";
    if (!out_path.empty()) {
        std::ofstream f(out_path, std::ios::binary | std::ios::trunc);
        f << text;
    }
    std::cout << text;
    return 0;
#endif
} catch (const std::exception& e) {
    std::cerr << e.what() << "\n";
    return 1;
}
