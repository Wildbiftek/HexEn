// Investigation B1-B4: Expanded Native DX12 <-> QNN (HTP & GPU) Memory Registration Probe.
// Tests all documented, valid Direct3D 12 heap types, sharing flags, placed/cross-adapter/UMA/
// GPU_UPLOAD heaps, and tensor shape/dtype variants against QnnMem_register(QNN_MEM_TYPE_DX12)
// on both QnnHtp.dll (Hexagon V81) and QnnGpu.dll (control), capturing QnnLog verbose diagnostics
// and running a real inference check if any HTP variant registers. Also probes B4 reverse direction
// (ID3D12Device3::OpenExistingHeapFromAddress on FastRPC ION, diagnostic-only check).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <QnnInterface.h>
#include <QnnLog.h>
#include <QnnMem.h>
#include <System/QnnSystemInterface.h>

#include "qnn_dep_check.hpp"
#include "qnn_ion_shm.hpp"
#include "third_party/json.hpp"

#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

std::mutex g_log_mu;
std::vector<std::string> g_log_lines;

void qnn_log_cb(const char* fmt, QnnLog_Level_t level, uint64_t /*ts*/, va_list args) {
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", args);
    std::string line = "[L" + std::to_string(int(level)) + "] " + buf;
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    std::lock_guard<std::mutex> lk(g_log_mu);
    g_log_lines.push_back(std::move(line));
}

void clear_logs() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    g_log_lines.clear();
}

std::string drain_logs() {
    std::lock_guard<std::mutex> lk(g_log_mu);
    std::string out;
    for (size_t i = 0; i < g_log_lines.size(); ++i) {
        if (i) out += " | ";
        out += g_log_lines[i];
    }
    g_log_lines.clear();
    return out;
}

const char* decode_qnn_mem_err(Qnn_ErrorHandle_t e) {
    switch (uint64_t(e)) {
        case QNN_SUCCESS: return "QNN_SUCCESS";
        case QNN_COMMON_ERROR_NOT_SUPPORTED: return "QNN_COMMON_ERROR_NOT_SUPPORTED";
        case QNN_COMMON_ERROR_MEM_ALLOC: return "QNN_COMMON_ERROR_MEM_ALLOC";
        case QNN_COMMON_ERROR_INVALID_ARGUMENT: return "QNN_COMMON_ERROR_INVALID_ARGUMENT";
        case QNN_MEM_ERROR_INVALID_ARGUMENT: return "QNN_MEM_ERROR_INVALID_ARGUMENT(0x1f40)";
        case QNN_MEM_ERROR_INVALID_HANDLE: return "QNN_MEM_ERROR_INVALID_HANDLE(0x1f41)";
        case QNN_MEM_ERROR_ALREADY_REGISTERED: return "QNN_MEM_ERROR_ALREADY_REGISTERED(0x1f42)";
        case QNN_MEM_ERROR_MAPPING: return "QNN_MEM_ERROR_MAPPING(0x1f43)";
        case QNN_MEM_ERROR_INVALID_SHAPE: return "QNN_MEM_ERROR_INVALID_SHAPE(0x1f44)";
        case QNN_MEM_ERROR_UNSUPPORTED_MEMTYPE: return "QNN_MEM_ERROR_UNSUPPORTED_MEMTYPE(0x1f45)";
        default: return "OTHER_QNN_ERROR";
    }
}

std::string hex64(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof(b), "0x%llx", (unsigned long long)v);
    return b;
}

struct BackendCtx {
    std::string name;
    HMODULE dll = nullptr;
    QNN_INTERFACE_VER_TYPE api{};
    Qnn_ApiVersion_t ver{};
    Qnn_LogHandle_t log = nullptr;
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    Qnn_Tensor_t qIn = QNN_TENSOR_INIT;
    Qnn_Tensor_t qOut = QNN_TENSOR_INIT;
    std::vector<uint32_t> inDims, outDims;
    uint32_t inBytes = 0, outBytes = 0;
    std::vector<uint8_t> bin;

    bool init(const fs::path& sdk, const wchar_t* dllName, const std::string& label, const fs::path& htpBundle) {
        name = label;
        dll = qnn_dep_check::load_runtime(sdk, dllName);
        if (!dll) return false;
        auto get = reinterpret_cast<decltype(&QnnInterface_getProviders)>(GetProcAddress(dll, "QnnInterface_getProviders"));
        if (!get) return false;
        const QnnInterface_t** provs = nullptr; uint32_t np = 0;
        if (get(&provs, &np) != QNN_SUCCESS || np == 0) return false;
        const QnnInterface_t* picked = provs[0];
        for (uint32_t i = 0; i < np; ++i) {
            if (provs[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
                provs[i]->apiVersion.coreApiVersion.minor >= QNN_API_VERSION_MINOR) {
                picked = provs[i]; break;
            }
        }
        ver = picked->apiVersion;
        api = picked->QNN_INTERFACE_VER_NAME;
        if (api.logCreate) api.logCreate(qnn_log_cb, QNN_LOG_LEVEL_VERBOSE, &log);
        if (api.backendCreate(log, nullptr, &backend) != QNN_SUCCESS) return false;
        if (api.deviceCreate) api.deviceCreate(log, nullptr, &device);

        if (!htpBundle.empty()) {
            auto sdll = qnn_dep_check::load_runtime(sdk, L"QnnSystem.dll");
            auto sget = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(GetProcAddress(sdll, "QnnSystemInterface_getProviders"));
            const QnnSystemInterface_t** sprovs = nullptr; uint32_t snp = 0;
            if (!sget || sget(&sprovs, &snp) != QNN_SUCCESS || snp == 0) return false;
            auto sys = sprovs[0]->QNN_SYSTEM_INTERFACE_VER_NAME;
            std::ifstream bf(htpBundle / "context" / "context.bin", std::ios::binary);
            if (!bf) return false;
            bf.seekg(0, std::ios::end); bin.resize(size_t(bf.tellg()));
            bf.seekg(0, std::ios::beg); bf.read(reinterpret_cast<char*>(bin.data()), std::streamsize(bin.size()));
            if (api.contextCreateFromBinary(backend, device, nullptr, bin.data(), bin.size(), &context, nullptr) != QNN_SUCCESS)
                return false;
            QnnSystemContext_Handle_t sh = nullptr;
            sys.systemContextCreate(&sh);
            const QnnSystemContext_BinaryInfo_t* bi = nullptr; Qnn_ContextBinarySize_t sz = 0;
            sys.systemContextGetBinaryInfo(sh, bin.data(), bin.size(), &bi, &sz);
            uint32_t ng = 0; const QnnSystemContext_GraphInfo_t* gs = nullptr;
            if (bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_1) { ng = bi->contextBinaryInfoV1.numGraphs; gs = bi->contextBinaryInfoV1.graphs; }
            else if (bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) { ng = bi->contextBinaryInfoV2.numGraphs; gs = bi->contextBinaryInfoV2.graphs; }
            else { ng = bi->contextBinaryInfoV3.numGraphs; gs = bi->contextBinaryInfoV3.graphs; }
            for (uint32_t i = 0; i < ng; ++i) {
                const char* nm = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_1) ? gs[i].graphInfoV1.graphName
                               : (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) ? gs[i].graphInfoV2.graphName
                                                                                             : gs[i].graphInfoV3.graphName;
                if (std::string("g_320") != nm) continue;
                const Qnn_Tensor_t* tin = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_1) ? gs[i].graphInfoV1.graphInputs
                                        : (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) ? gs[i].graphInfoV2.graphInputs
                                                                                                      : gs[i].graphInfoV3.graphInputs;
                const Qnn_Tensor_t* tout = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_1) ? gs[i].graphInfoV1.graphOutputs
                                         : (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) ? gs[i].graphInfoV2.graphOutputs
                                                                                                       : gs[i].graphInfoV3.graphOutputs;
                qIn = tin[0]; qOut = tout[0];
                inDims.assign(qIn.v1.dimensions, qIn.v1.dimensions + qIn.v1.rank);
                outDims.assign(qOut.v1.dimensions, qOut.v1.dimensions + qOut.v1.rank);
                qIn.v1.dimensions = inDims.data();
                qOut.v1.dimensions = outDims.data();
                inBytes = 2; for (auto d : inDims) inBytes *= d;
                outBytes = 2; for (auto d : outDims) outBytes *= d;
                api.graphRetrieve(context, nm, &graph);
                break;
            }
            sys.systemContextFree(sh);
        } else {
            if (api.contextCreate(backend, device, nullptr, &context) != QNN_SUCCESS) return false;
            inDims = {1, 192, 320, 16};
            inBytes = 1 * 192 * 320 * 16 * 2;
        }
        return context != nullptr;
    }

    ~BackendCtx() {
        if (context && api.contextFree) api.contextFree(context, nullptr);
        if (device && api.deviceFree) api.deviceFree(device);
        if (backend && api.backendFree) api.backendFree(backend);
        if (log && api.logFree) api.logFree(log);
    }
};

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    fs::path sdk = qnn_dep_check::resolve_qnn_sdk_dir();
    fs::path bundle = "models/dlss5_presetb_unified";

    // Query D3D12 device & UMA capabilities
    ComPtr<IDXGIFactory4> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) { printf("CreateDXGIFactory1 failed\n"); return 1; }
    ComPtr<IDXGIAdapter1> adp;
    fac->EnumAdapters1(0, &adp);
    DXGI_ADAPTER_DESC1 desc{};
    adp->GetDesc1(&desc);
    char adpName[256]{};
    WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, adpName, sizeof(adpName), nullptr, nullptr);

    ComPtr<ID3D12Device> dev;
    if (FAILED(D3D12CreateDevice(adp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        printf("D3D12CreateDevice failed\n"); return 1;
    }
    D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
    dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch));
    D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
    const bool hasOpt16 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16)));

    printf("=== DX12 ADAPTER & UMA CAPABILITIES ===\n");
    printf("Adapter: %s | UMA=%d CacheCoherentUMA=%d TileBased=%d GPUUploadHeap=%d\n",
           adpName, int(arch.UMA), int(arch.CacheCoherentUMA), int(arch.TileBasedRenderer),
           int(hasOpt16 && opt16.GPUUploadHeapSupported));

    BackendCtx htp, gpu;
    const bool htpOk = htp.init(sdk, L"QnnHtp.dll", "QnnHtp(V81)", bundle);
    clear_logs();
    const bool gpuOk = gpu.init(sdk, L"QnnGpu.dll", "QnnGpu(Adreno)", {});
    const std::string gpuInitLog = drain_logs();
    printf("QnnHtp init=%d (core=%u.%u.%u, backend=%u.%u.%u, g_320 inBytes=%u)\n",
           int(htpOk), htp.ver.coreApiVersion.major, htp.ver.coreApiVersion.minor, htp.ver.coreApiVersion.patch,
           htp.ver.backendApiVersion.major, htp.ver.backendApiVersion.minor, htp.ver.backendApiVersion.patch,
           htp.inBytes);
    printf("QnnGpu init=%d (core=%u.%u.%u, backend=%u.%u.%u) %s\n",
           int(gpuOk), gpu.ver.coreApiVersion.major, gpu.ver.coreApiVersion.minor, gpu.ver.coreApiVersion.patch,
           gpu.ver.backendApiVersion.major, gpu.ver.backendApiVersion.minor, gpu.ver.backendApiVersion.patch,
           gpuOk ? "" : gpuInitLog.c_str());

    const uint64_t bytes = htpOk ? htp.inBytes : (192u * 320u * 16u * 2u);
    Json results = Json::array();

    auto probe_backend = [&](BackendCtx& b, const char* caseName, const char* handleKind,
                             void* handleVal, std::vector<uint32_t> dims, Qnn_DataType_t dtype,
                             bool tryExec) {
        if (!b.context || !b.api.memRegister) return;
        clear_logs();
        Qnn_MemDescriptor_t md = QNN_MEM_DESCRIPTOR_INIT;
        md.memShape = {uint32_t(dims.size()), dims.data(), nullptr};
        md.dataType = dtype;
        md.memType = QNN_MEM_TYPE_DX12;
        md.dx12BufInfo.resourceHandle = handleVal;
        Qnn_MemHandle_t mh = nullptr;
        Qnn_ErrorHandle_t err = b.api.memRegister(b.context, &md, 1, &mh);
        std::string logs = drain_logs();
        bool execOk = false;
        uint64_t execDiffs = 0;
        if (err == QNN_SUCCESS && mh) {
            if (tryExec && b.graph) {
                std::vector<uint16_t> outReg(b.outBytes / 2u, 0xAAAA);
                std::vector<uint16_t> inZero(b.inBytes / 2u, 0);
                std::vector<uint16_t> outRef(b.outBytes / 2u, 0x5555);
                Qnn_Tensor_t tin = b.qIn; tin.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE; tin.v1.memHandle = mh;
                Qnn_Tensor_t tout = b.qOut; tout.v1.memType = QNN_TENSORMEMTYPE_RAW; tout.v1.clientBuf = {outReg.data(), b.outBytes};
                Qnn_ErrorHandle_t exErr = b.api.graphExecute(b.graph, &tin, 1, &tout, 1, nullptr, nullptr);
                Qnn_Tensor_t rin = b.qIn; rin.v1.memType = QNN_TENSORMEMTYPE_RAW; rin.v1.clientBuf = {inZero.data(), b.inBytes};
                Qnn_Tensor_t rout = b.qOut; rout.v1.memType = QNN_TENSORMEMTYPE_RAW; rout.v1.clientBuf = {outRef.data(), b.outBytes};
                Qnn_ErrorHandle_t refErr = b.api.graphExecute(b.graph, &rin, 1, &rout, 1, nullptr, nullptr);
                if (exErr == QNN_SUCCESS && refErr == QNN_SUCCESS) {
                    execOk = true;
                    for (size_t i = 0; i < outRef.size(); ++i) if (outReg[i] != outRef[i]) ++execDiffs;
                }
            }
            b.api.memDeRegister(&mh, 1);
        }
        printf("  [%-13s] %-36s %-10s -> %s (%s)%s%s\n",
               b.name.c_str(), caseName, handleKind,
               hex64(uint64_t(err)).c_str(), decode_qnn_mem_err(err),
               execOk ? (" [EXEC_OK diffs=" + std::to_string(execDiffs) + "]").c_str() : "",
               logs.empty() ? "" : (" | log: " + logs.substr(0, 180)).c_str());
        results.push_back({
            {"backend", b.name}, {"case", caseName}, {"handle_kind", handleKind},
            {"qnn_error", hex64(uint64_t(err))}, {"decoded", decode_qnn_mem_err(err)},
            {"registered", err == QNN_SUCCESS && mh != nullptr},
            {"exec_ok", execOk}, {"exec_diffs", execDiffs}, {"qnn_log", logs},
        });
    };

    auto run_committed = [&](const char* name, D3D12_HEAP_PROPERTIES hp, D3D12_HEAP_FLAGS hf,
                             D3D12_RESOURCE_FLAGS rf, D3D12_RESOURCE_STATES st) {
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
                               DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, rf};
        ComPtr<ID3D12Resource> res;
        HRESULT hr = dev->CreateCommittedResource(&hp, hf, &rd, st, nullptr, IID_PPV_ARGS(&res));
        if (FAILED(hr)) {
            printf("  [D3D12 SKIP   ] %-36s CreateCommittedResource hr=0x%08x\n", name, unsigned(hr));
            return;
        }
        probe_backend(htp, name, "ID3D12Res*", res.Get(), htp.inDims, QNN_DATATYPE_UFIXED_POINT_16, true);
        if (gpuOk) probe_backend(gpu, name, "ID3D12Res*", res.Get(), gpu.inDims, QNN_DATATYPE_FLOAT_32, false);
    };

    printf("\n=== B3 EXPANDED DX12 -> QNN_MEM_TYPE_DX12 MATRIX ===\n");
    // 1-2. Default committed non-shared & shared
    run_committed("default_nonshared", {D3D12_HEAP_TYPE_DEFAULT}, D3D12_HEAP_FLAG_NONE,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    run_committed("default_shared", {D3D12_HEAP_TYPE_DEFAULT}, D3D12_HEAP_FLAG_SHARED,
                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    run_committed("default_shared_noflags", {D3D12_HEAP_TYPE_DEFAULT}, D3D12_HEAP_FLAG_SHARED,
                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON);

    // 3. Upload & Readback (D3D12 forbids D3D12_HEAP_FLAG_SHARED on CPU-visible heaps)
    run_committed("upload_nonshared", {D3D12_HEAP_TYPE_UPLOAD}, D3D12_HEAP_FLAG_NONE,
                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    run_committed("readback_nonshared", {D3D12_HEAP_TYPE_READBACK}, D3D12_HEAP_FLAG_NONE,
                  D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

    // 4. Custom UMA L0 Write-Back & Write-Combine (CPU-visible UMA heaps require FLAG_NONE)
    {
        D3D12_HEAP_PROPERTIES wb{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0, 0, 0};
        run_committed("custom_uma_L0_wb", wb, D3D12_HEAP_FLAG_NONE,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        D3D12_HEAP_PROPERTIES wc{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE, D3D12_MEMORY_POOL_L0, 0, 0};
        run_committed("custom_uma_L0_wc", wc, D3D12_HEAP_FLAG_NONE,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    }

    // 5. GPU_UPLOAD heap (if supported; CPU-visible so FLAG_NONE)
    if (hasOpt16 && opt16.GPUUploadHeapSupported) {
        run_committed("gpu_upload_nonshared", {static_cast<D3D12_HEAP_TYPE>(5)}, D3D12_HEAP_FLAG_NONE,
                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    }

    // 6. Explicit shared heap + placed resource (regular shared & cross-adapter shared)
    auto run_placed = [&](const char* name, D3D12_HEAP_FLAGS hf, D3D12_RESOURCE_FLAGS rf) {
        D3D12_HEAP_DESC hd{};
        hd.SizeInBytes = (bytes + 65535u) & ~65535ull;
        hd.Properties = {D3D12_HEAP_TYPE_DEFAULT};
        hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        hd.Flags = hf;
        ComPtr<ID3D12Heap> heap;
        HRESULT hr = dev->CreateHeap(&hd, IID_PPV_ARGS(&heap));
        if (FAILED(hr)) { printf("  [D3D12 SKIP   ] %-36s CreateHeap hr=0x%08x\n", name, unsigned(hr)); return; }
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
                               DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, rf};
        ComPtr<ID3D12Resource> res;
        hr = dev->CreatePlacedResource(heap.Get(), 0, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res));
        if (FAILED(hr)) { printf("  [D3D12 SKIP   ] %-36s CreatePlacedResource hr=0x%08x\n", name, unsigned(hr)); return; }
        probe_backend(htp, name, "ID3D12Res*", res.Get(), htp.inDims, QNN_DATATYPE_UFIXED_POINT_16, true);
        if (gpuOk) probe_backend(gpu, name, "ID3D12Res*", res.Get(), gpu.inDims, QNN_DATATYPE_FLOAT_32, false);
    };
    run_placed("placed_shared_heap", D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    run_placed("placed_cross_adapter_heap",
               D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER,
               D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER);

    // 7. Flat 1D shape + UINT8 / FLOAT32 check on default_shared (ruling out shape/dtype cause of 0x1f41)
    {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1,
                               DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        ComPtr<ID3D12Resource> res;
        if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)))) {
            probe_backend(htp, "default_shared_1d_u8", "ID3D12Res*", res.Get(), {uint32_t(bytes)}, QNN_DATATYPE_UINT_8, false);
            probe_backend(htp, "default_shared_1d_f32", "ID3D12Res*", res.Get(), {uint32_t(bytes / 4)}, QNN_DATATYPE_FLOAT_32, false);
        }
    }

    // 8. B4 Reverse ownership check (diagnostic-only check, NOT for production!): OpenExistingHeapFromAddress on FastRPC ION
    printf("\n=== B4 REVERSE DIRECTION CHECK (ID3D12Device3::OpenExistingHeapFromAddress on FastRPC ION) ===\n");
    Json b4 = {{"tested", false}};
    {
        qnn_ion_shm::IonSharedManager ion;
        if (htpOk && ion.init(htp.api, htp.context)) {
            int fd = -1;
            void* p = ion.alloc_ion(65536, &fd);
            ComPtr<ID3D12Device3> dev3;
            if (p && SUCCEEDED(dev.As(&dev3))) {
                ComPtr<ID3D12Heap> exHeap;
                HRESULT ohr = dev3->OpenExistingHeapFromAddress(p, IID_PPV_ARGS(&exHeap));
                b4 = {
                    {"tested", true},
                    {"ion_heap_id", ion.heap_id()},
                    {"hresult", hex64(uint32_t(ohr))},
                    {"succeeded", SUCCEEDED(ohr)},
                    {"production_legal", false},
                    {"note", "Microsoft documents OpenExistingHeapFromAddress as diagnostic/PIX-only; not used in production DX12."},
                };
                printf("  OpenExistingHeapFromAddress(FastRPC_ION_heap%d_fd%d) -> hr=0x%08x (%s) [NOTE: MS diagnostic-only API, not for production]\n",
                       ion.heap_id(), fd, unsigned(ohr), SUCCEEDED(ohr) ? "SUCCEEDED" : "FAILED");
            }
            if (p) ion.free_ion(p);
        }
    }

    // Write structured JSON report
    fs::create_directories("results/probes/dx12_qnn_mem");
    Json out = {
        {"adapter", adpName},
        {"uma", bool(arch.UMA)},
        {"cache_coherent_uma", bool(arch.CacheCoherentUMA)},
        {"gpu_upload_heap_supported", bool(hasOpt16 && opt16.GPUUploadHeapSupported)},
        {"htp_init_ok", htpOk},
        {"htp_backend_ver", std::to_string(htp.ver.backendApiVersion.major) + "." + std::to_string(htp.ver.backendApiVersion.minor) + "." + std::to_string(htp.ver.backendApiVersion.patch)},
        {"gpu_init_ok", gpuOk},
        {"gpu_backend_ver", std::to_string(gpu.ver.backendApiVersion.major) + "." + std::to_string(gpu.ver.backendApiVersion.minor) + "." + std::to_string(gpu.ver.backendApiVersion.patch)},
        {"b4_reverse_open_existing_heap", b4},
        {"cases", results},
    };
    std::ofstream f("results/probes/dx12_qnn_mem/probe_report.json");
    f << out.dump(2) << "\n";
    printf("\nSaved JSON -> results/probes/dx12_qnn_mem/probe_report.json\n");
    return 0;
}
