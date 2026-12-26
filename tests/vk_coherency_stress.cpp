// Investigation A4: Deterministic Cross-Device Memory Coherency Stress Suite
// Covers all 7 directions (CPU->GPU, GPU->CPU, CPU->HTP, HTP->CPU, GPU->HTP, HTP->GPU, GPU->HTP->GPU),
// coherent (mt=4/6) & non-coherent (mt=3) Vulkan memory types with explicit flush/invalidate,
// alternating adversarial & randomized inputs, partial-buffer updates, 36x 3-slot IonSlotRing wraparound
// with ticketed generation-token reuse, 4096 B trailing sentinel canaries, backend resize/restart,
// and QNN HTP context restart.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define VK_NO_PROTOTYPES
#include <windows.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <vulkan/vulkan.h>
#include <QnnInterface.h>
#include <System/QnnSystemInterface.h>

#include "vulkan_apex.hpp"
#include "universal_teacher_engine.hpp"
#include "qnn_dep_check.hpp"
#include "qnn_ion_shm.hpp"
#include "vk_ion_ring.hpp"
#include "third_party/json.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;
using Microsoft::WRL::ComPtr;

namespace {

void check(bool cond, const char* msg) {
    if (!cond) throw std::runtime_error(std::string("[vk_coherency_stress] FAIL: ") + msg);
}

void vk_ok(VkResult r, const char* msg) {
    if (r != VK_SUCCESS) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "[vk_coherency_stress] %s failed (VkResult=%d)", msg, int(r));
        throw std::runtime_error(buf);
    }
}

void q_ok(Qnn_ErrorHandle_t e, const char* msg) {
    if (e != QNN_SUCCESS) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "[vk_coherency_stress] %s failed (QNN=0x%llx)", msg, (unsigned long long)e);
        throw std::runtime_error(buf);
    }
}

double qpc_ms() {
    static double scale = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER t{};
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) * scale;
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

void fill_canary(uint8_t* p, size_t n, uint8_t tag) {
    for (size_t i = 0; i < n; ++i) p[i] = uint8_t((tag ^ uint8_t(i * 131u + 17u)) & 0xFFu);
}

size_t check_canary(const uint8_t* p, size_t n, uint8_t tag) {
    size_t bad = 0;
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != uint8_t((tag ^ uint8_t(i * 131u + 17u)) & 0xFFu)) ++bad;
    }
    return bad;
}

// Raw Vulkan harness to test coherent (mt=6 / mt=4) AND non-coherent (mt=3) CPU<->GPU + HTP->GPU transfers.
struct RawVkCoherency {
    HMODULE dll = nullptr;
    VkInstance inst = VK_NULL_HANDLE;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mp{};
    uint64_t hostAlign = 4096;

    PFN_vkDestroyInstance vkDestroyInstance = nullptr;
    PFN_vkDestroyDevice vkDestroyDevice = nullptr;
    PFN_vkCreateBuffer vkCreateBuffer = nullptr;
    PFN_vkDestroyBuffer vkDestroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements vkGetBufferMemoryRequirements = nullptr;
    PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT = nullptr;
    PFN_vkAllocateMemory vkAllocateMemory = nullptr;
    PFN_vkFreeMemory vkFreeMemory = nullptr;
    PFN_vkBindBufferMemory vkBindBufferMemory = nullptr;
    PFN_vkMapMemory vkMapMemory = nullptr;
    PFN_vkUnmapMemory vkUnmapMemory = nullptr;
    PFN_vkFlushMappedMemoryRanges vkFlushMappedMemoryRanges = nullptr;
    PFN_vkInvalidateMappedMemoryRanges vkInvalidateMappedMemoryRanges = nullptr;
    PFN_vkResetCommandBuffer vkResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer vkEndCommandBuffer = nullptr;
    PFN_vkCmdCopyBuffer vkCmdCopyBuffer = nullptr;
    PFN_vkCmdPipelineBarrier vkCmdPipelineBarrier = nullptr;
    PFN_vkQueueSubmit vkQueueSubmit = nullptr;
    PFN_vkResetFences vkResetFences = nullptr;
    PFN_vkWaitForFences vkWaitForFences = nullptr;
    PFN_vkDestroyCommandPool vkDestroyCommandPool = nullptr;
    PFN_vkDestroyFence vkDestroyFence = nullptr;

    void init() {
        dll = LoadLibraryW(L"vulkan-1.dll");
        check(dll != nullptr, "LoadLibrary(vulkan-1.dll)");
        auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(dll, "vkGetInstanceProcAddr"));
        auto createInst = reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"));
        VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        ai.apiVersion = VK_API_VERSION_1_4;
        VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        ici.pApplicationInfo = &ai;
        vk_ok(createInst(&ici, nullptr, &inst), "vkCreateInstance");
        vkDestroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(gipa(inst, "vkDestroyInstance"));
        auto enumPd = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(inst, "vkEnumeratePhysicalDevices"));
        auto getProps2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(inst, "vkGetPhysicalDeviceProperties2"));
        auto getMp = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(gipa(inst, "vkGetPhysicalDeviceMemoryProperties"));
        auto createDev = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst, "vkCreateDevice"));
        auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(inst, "vkGetDeviceProcAddr"));
        uint32_t cnt = 0;
        vk_ok(enumPd(inst, &cnt, nullptr), "vkEnumeratePhysicalDevices(count)");
        check(cnt > 0, "at least 1 VkPhysicalDevice");
        std::vector<VkPhysicalDevice> pds(cnt);
        vk_ok(enumPd(inst, &cnt, pds.data()), "vkEnumeratePhysicalDevices(list)");
        pd = pds[0];
        for (auto cand : pds) {
            VkPhysicalDeviceProperties2 tp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            getProps2(cand, &tp);
            if (std::strstr(tp.properties.deviceName, "Adreno") || std::strstr(tp.properties.deviceName, "Qualcomm")) {
                pd = cand;
                break;
            }
        }
        VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hp};
        getProps2(pd, &p2);
        hostAlign = std::max<uint64_t>(4096u, hp.minImportedHostPointerAlignment);
        getMp(pd, &mp);

        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &prio;
        const char* exts[] = { VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME };
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = 1; dci.ppEnabledExtensionNames = exts;
        vk_ok(createDev(pd, &dci, nullptr, &dev), "vkCreateDevice");

        auto getQ = reinterpret_cast<PFN_vkGetDeviceQueue>(gdpa(dev, "vkGetDeviceQueue"));
        getQ(dev, 0, 0, &queue);
        auto createCp = reinterpret_cast<PFN_vkCreateCommandPool>(gdpa(dev, "vkCreateCommandPool"));
        auto allocCb = reinterpret_cast<PFN_vkAllocateCommandBuffers>(gdpa(dev, "vkAllocateCommandBuffers"));
        auto createFence = reinterpret_cast<PFN_vkCreateFence>(gdpa(dev, "vkCreateFence"));
        vkDestroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gdpa(dev, "vkDestroyDevice"));
        vkCreateBuffer = reinterpret_cast<PFN_vkCreateBuffer>(gdpa(dev, "vkCreateBuffer"));
        vkDestroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(gdpa(dev, "vkDestroyBuffer"));
        vkGetBufferMemoryRequirements = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(gdpa(dev, "vkGetBufferMemoryRequirements"));
        vkGetMemoryHostPointerPropertiesEXT = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(gdpa(dev, "vkGetMemoryHostPointerPropertiesEXT"));
        vkAllocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(gdpa(dev, "vkAllocateMemory"));
        vkFreeMemory = reinterpret_cast<PFN_vkFreeMemory>(gdpa(dev, "vkFreeMemory"));
        vkBindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(gdpa(dev, "vkBindBufferMemory"));
        vkMapMemory = reinterpret_cast<PFN_vkMapMemory>(gdpa(dev, "vkMapMemory"));
        vkUnmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(gdpa(dev, "vkUnmapMemory"));
        vkFlushMappedMemoryRanges = reinterpret_cast<PFN_vkFlushMappedMemoryRanges>(gdpa(dev, "vkFlushMappedMemoryRanges"));
        vkInvalidateMappedMemoryRanges = reinterpret_cast<PFN_vkInvalidateMappedMemoryRanges>(gdpa(dev, "vkInvalidateMappedMemoryRanges"));
        vkResetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(gdpa(dev, "vkResetCommandBuffer"));
        vkBeginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(gdpa(dev, "vkBeginCommandBuffer"));
        vkEndCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(gdpa(dev, "vkEndCommandBuffer"));
        vkCmdCopyBuffer = reinterpret_cast<PFN_vkCmdCopyBuffer>(gdpa(dev, "vkCmdCopyBuffer"));
        vkCmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(gdpa(dev, "vkCmdPipelineBarrier"));
        vkQueueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(gdpa(dev, "vkQueueSubmit"));
        vkResetFences = reinterpret_cast<PFN_vkResetFences>(gdpa(dev, "vkResetFences"));
        vkWaitForFences = reinterpret_cast<PFN_vkWaitForFences>(gdpa(dev, "vkWaitForFences"));
        vkDestroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(gdpa(dev, "vkDestroyCommandPool"));
        vkDestroyFence = reinterpret_cast<PFN_vkDestroyFence>(gdpa(dev, "vkDestroyFence"));

        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        vk_ok(createCp(dev, &cpci, nullptr, &pool), "vkCreateCommandPool");
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = pool; cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; cbai.commandBufferCount = 1;
        vk_ok(allocCb(dev, &cbai, &cmd), "vkAllocateCommandBuffers");
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vk_ok(createFence(dev, &fci, nullptr, &fence), "vkCreateFence");
    }

    ~RawVkCoherency() {
        if (dev) {
            if (fence) vkDestroyFence(dev, fence, nullptr);
            if (pool) vkDestroyCommandPool(dev, pool, nullptr);
            vkDestroyDevice(dev, nullptr);
        }
        if (inst) vkDestroyInstance(inst, nullptr);
        if (dll) FreeLibrary(dll);
    }

    uint32_t find_mt(uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags forbid = 0) const {
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            if (!(bits & (1u << i))) continue;
            auto f = mp.memoryTypes[i].propertyFlags;
            if ((f & want) == want && (f & forbid) == 0) return i;
        }
        return UINT32_MAX;
    }

    struct RawBuf {
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* mapped = nullptr;
        uint32_t mt = UINT32_MAX;
        bool coherent = false;
        bool cached = false;
        size_t size = 0;
    };

    RawBuf alloc_buf(size_t bytes, VkMemoryPropertyFlags want, VkMemoryPropertyFlags forbid = 0) {
        RawBuf b{}; b.size = bytes;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vk_ok(vkCreateBuffer(dev, &bci, nullptr, &b.buf), "vkCreateBuffer");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, b.buf, &mr);
        b.mt = find_mt(mr.memoryTypeBits, want, forbid);
        if (b.mt == UINT32_MAX) {
            vkDestroyBuffer(dev, b.buf, nullptr);
            b.buf = VK_NULL_HANDLE;
            return b;
        }
        auto pf = mp.memoryTypes[b.mt].propertyFlags;
        b.coherent = (pf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        b.cached = (pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, b.mt};
        vk_ok(vkAllocateMemory(dev, &mai, nullptr, &b.mem), "vkAllocateMemory");
        vk_ok(vkBindBufferMemory(dev, b.buf, b.mem, 0), "vkBindBufferMemory");
        vk_ok(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory");
        return b;
    }

    RawBuf import_ion(void* hostPtr, size_t bytes) {
        RawBuf b{}; b.size = bytes;
        VkExternalMemoryBufferCreateInfo emb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        emb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &emb};
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vk_ok(vkCreateBuffer(dev, &bci, nullptr, &b.buf), "vkCreateBuffer(ion)");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, b.buf, &mr);
        check(mr.size <= bytes, "mr.size <= ion bytes");
        VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        vk_ok(vkGetMemoryHostPointerPropertiesEXT(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, hostPtr, &hpp),
              "vkGetMemoryHostPointerPropertiesEXT");
        uint32_t mask = mr.memoryTypeBits & hpp.memoryTypeBits;
        b.mt = find_mt(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (b.mt == UINT32_MAX) b.mt = find_mt(mask, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        check(b.mt != UINT32_MAX, "HOST_VISIBLE external ION type");
        auto pf = mp.memoryTypes[b.mt].propertyFlags;
        b.coherent = (pf & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        b.cached = (pf & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) != 0;
        VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = hostPtr;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, bytes, b.mt};
        vk_ok(vkAllocateMemory(dev, &mai, nullptr, &b.mem), "vkAllocateMemory(ion)");
        vk_ok(vkBindBufferMemory(dev, b.buf, b.mem, 0), "vkBindBufferMemory(ion)");
        vk_ok(vkMapMemory(dev, b.mem, 0, VK_WHOLE_SIZE, 0, &b.mapped), "vkMapMemory(ion)");
        check(b.mapped == hostPtr, "vkMapMemory(ion) == hostPtr");
        return b;
    }

    void free_buf(RawBuf& b) {
        if (b.mapped && b.mem) vkUnmapMemory(dev, b.mem);
        if (b.buf) vkDestroyBuffer(dev, b.buf, nullptr);
        if (b.mem) vkFreeMemory(dev, b.mem, nullptr);
        b = {};
    }

    void gpu_copy(const RawBuf& src, const RawBuf& dst, size_t offset, size_t len) {
        if (!src.coherent) {
            VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, src.mem, 0, VK_WHOLE_SIZE};
            vk_ok(vkFlushMappedMemoryRanges(dev, 1, &mr), "vkFlushMappedMemoryRanges");
        }
        vk_ok(vkResetCommandBuffer(cmd, 0), "vkResetCommandBuffer");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vk_ok(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");
        VkMemoryBarrier mbIn{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mbIn, 0, nullptr, 0, nullptr);
        VkBufferCopy reg{offset, offset, len};
        vkCmdCopyBuffer(cmd, src.buf, dst.buf, 1, &reg);
        VkMemoryBarrier mbOut{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mbOut, 0, nullptr, 0, nullptr);
        vk_ok(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        vk_ok(vkResetFences(dev, 1, &fence), "vkResetFences");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1; si.pCommandBuffers = &cmd;
        vk_ok(vkQueueSubmit(queue, 1, &si, fence), "vkQueueSubmit");
        vk_ok(vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000ull), "vkWaitForFences");
        if (!dst.coherent) {
            VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, nullptr, dst.mem, 0, VK_WHOLE_SIZE};
            vk_ok(vkInvalidateMappedMemoryRanges(dev, 1, &mr), "vkInvalidateMappedMemoryRanges");
        }
    }
};

struct QnnSingleGraph {
    HMODULE dll = nullptr;
    QNN_INTERFACE_VER_TYPE api{};
    QNN_SYSTEM_INTERFACE_VER_TYPE sys{};
    Qnn_BackendHandle_t backend = nullptr;
    Qnn_DeviceHandle_t device = nullptr;
    Qnn_ContextHandle_t context = nullptr;
    Qnn_GraphHandle_t graph = nullptr;
    Qnn_Tensor_t qIn = QNN_TENSOR_INIT;
    Qnn_Tensor_t qOut = QNN_TENSOR_INIT;
    std::vector<uint32_t> inDims, outDims;
    uint32_t inBytes = 0, outBytes = 0;
    int gw = 0, gh = 0, fw = 0, fh = 0;
    std::string gname, weightsFile;
    std::vector<uint8_t> bin;

    void open(const fs::path& bundle, const std::string& wantGraph) {
        gname = wantGraph;
        fs::path sdk = qnn_dep_check::resolve_qnn_sdk_dir();
        dll = qnn_dep_check::load_runtime(sdk, L"QnnHtp.dll");
        check(dll != nullptr, "load QnnHtp.dll");
        auto get = reinterpret_cast<decltype(&QnnInterface_getProviders)>(GetProcAddress(dll, "QnnInterface_getProviders"));
        const QnnInterface_t** prov = nullptr; uint32_t np = 0;
        q_ok(get(&prov, &np), "QnnInterface_getProviders");
        for (uint32_t i = 0; i < np; ++i) {
            if (prov[i]->apiVersion.coreApiVersion.major == QNN_API_VERSION_MAJOR &&
                prov[i]->apiVersion.coreApiVersion.minor >= QNN_API_VERSION_MINOR) {
                api = prov[i]->QNN_INTERFACE_VER_NAME; break;
            }
        }
        auto sdll = qnn_dep_check::load_runtime(sdk, L"QnnSystem.dll");
        check(sdll != nullptr, "load QnnSystem.dll");
        auto sget = reinterpret_cast<decltype(&QnnSystemInterface_getProviders)>(GetProcAddress(sdll, "QnnSystemInterface_getProviders"));
        const QnnSystemInterface_t** sprovs = nullptr; uint32_t snp = 0;
        q_ok(sget(&sprovs, &snp), "QnnSystemInterface_getProviders");
        sys = sprovs[0]->QNN_SYSTEM_INTERFACE_VER_NAME;

        std::ifstream mf(bundle / "unified_manifest.json");
        Json man; mf >> man;
        std::ifstream cf(bundle / "context" / "context.bin", std::ios::binary);
        check(cf.good(), "open context/context.bin");
        cf.seekg(0, std::ios::end);
        bin.resize(size_t(cf.tellg()));
        cf.seekg(0, std::ios::beg);
        cf.read(reinterpret_cast<char*>(bin.data()), std::streamsize(bin.size()));
        for (const auto& g : man["graphs"]) {
            if (g["name"].get<std::string>() == wantGraph) {
                gw = g["valid"][0].get<int>(); gh = g["valid"][1].get<int>();
                fw = g["field"][0].get<int>(); fh = g["field"][1].get<int>();
                weightsFile = g.value("weights_file", std::string("weights_") + wantGraph + ".bin");
                break;
            }
        }
        check(gw > 0 && gh > 0, "graph found in manifest");
        load_context();
    }

    void load_context() {
        q_ok(api.backendCreate(nullptr, nullptr, &backend), "backendCreate");
        if (api.deviceCreate) q_ok(api.deviceCreate(nullptr, nullptr, &device), "deviceCreate");
        q_ok(api.contextCreateFromBinary(backend, device, nullptr, bin.data(), bin.size(), &context, nullptr),
             "contextCreateFromBinary");
        QnnSystemContext_Handle_t sh = nullptr;
        q_ok(sys.systemContextCreate(&sh), "systemContextCreate");
        const QnnSystemContext_BinaryInfo_t* bi = nullptr;
        Qnn_ContextBinarySize_t sz = 0;
        q_ok(sys.systemContextGetBinaryInfo(sh, bin.data(), bin.size(), &bi, &sz), "getBinaryInfo");
        uint32_t ng = 0; const QnnSystemContext_GraphInfo_t* gs = nullptr;
        if (bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_1) {
            ng = bi->contextBinaryInfoV1.numGraphs; gs = bi->contextBinaryInfoV1.graphs;
        } else if (bi->version == QNN_SYSTEM_CONTEXT_BINARY_INFO_VERSION_2) {
            ng = bi->contextBinaryInfoV2.numGraphs; gs = bi->contextBinaryInfoV2.graphs;
        } else {
            ng = bi->contextBinaryInfoV3.numGraphs; gs = bi->contextBinaryInfoV3.graphs;
        }
        for (uint32_t i = 0; i < ng; ++i) {
            const char* nm = (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_1) ? gs[i].graphInfoV1.graphName
                           : (gs[i].version == QNN_SYSTEM_CONTEXT_GRAPH_INFO_VERSION_2) ? gs[i].graphInfoV2.graphName
                                                                                         : gs[i].graphInfoV3.graphName;
            if (gname != nm) continue;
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
            q_ok(api.graphRetrieve(context, nm, &graph), "graphRetrieve");
            break;
        }
        sys.systemContextFree(sh);
        check(graph != nullptr, "graphRetrieve");
    }

    void close_context() {
        if (context) { api.contextFree(context, nullptr); context = nullptr; }
        if (device && api.deviceFree) { api.deviceFree(device); device = nullptr; }
        if (backend) { api.backendFree(backend); backend = nullptr; }
        graph = nullptr;
    }

    ~QnnSingleGraph() { close_context(); }
};

} // namespace

int main() {
    try {
        const fs::path bundle = "models/dlss5_presetb_unified";
        constexpr size_t kCanary = 4096;

        // ===== PART 1: CPU <-> GPU COHERENT (mt=6) vs NON-COHERENT (mt=3) + PARTIAL UPDATES =====
        RawVkCoherency rvk;
        rvk.init();
        std::mt19937 rng(0xA4C0FFEEu);
        auto run_cpu_gpu_mode = [&](const char* label, VkMemoryPropertyFlags want, VkMemoryPropertyFlags forbid) {
            constexpr size_t kBytes = 256 * 1024;
            auto src = rvk.alloc_buf(kBytes, want, forbid);
            if (src.mt == UINT32_MAX) {
                printf("[A4 CPU<->GPU] %-22s | UNAVAILABLE on installed Adreno driver (no buffer memType matches want=0x%x forbid=0x%x)\n",
                       label, unsigned(want), unsigned(forbid));
                return;
            }
            auto dst = rvk.alloc_buf(kBytes, want, forbid);
            std::vector<uint8_t> expected(kBytes), tmp(kBytes);
            double total_ms = 0.0;
            for (int iter = 0; iter < 12; ++iter) {
                if (iter < 4) {
                    // Alternating adversarial bit patterns (0xA5 / 0x5A / 0xFF / 0x00)
                    const uint8_t pat = (iter == 0) ? 0xA5 : (iter == 1) ? 0x5A : (iter == 2) ? 0xFF : 0x00;
                    std::memset(expected.data(), pat, kBytes);
                    std::memcpy(src.mapped, expected.data(), kBytes);
                    std::memset(dst.mapped, uint8_t(~pat), kBytes);
                    double t0 = qpc_ms();
                    rvk.gpu_copy(src, dst, 0, kBytes);
                    total_ms += qpc_ms() - t0;
                } else if (iter < 8) {
                    // Full randomized payloads
                    for (size_t i = 0; i < kBytes; ++i) expected[i] = uint8_t(rng() & 0xFFu);
                    std::memcpy(src.mapped, expected.data(), kBytes);
                    double t0 = qpc_ms();
                    rvk.gpu_copy(src, dst, 0, kBytes);
                    total_ms += qpc_ms() - t0;
                } else {
                    // Partial-buffer updates (64 KiB interior slice while outer bytes must remain unchanged)
                    const size_t off = size_t(iter - 8) * 32768u + 4096u;
                    const size_t len = 65536u;
                    for (size_t i = 0; i < len; ++i) expected[off + i] = uint8_t(rng() & 0xFFu);
                    std::memcpy(static_cast<uint8_t*>(src.mapped) + off, expected.data() + off, len);
                    double t0 = qpc_ms();
                    rvk.gpu_copy(src, dst, off, len);
                    total_ms += qpc_ms() - t0;
                }
                std::memcpy(tmp.data(), dst.mapped, kBytes);
                check(tmp == expected, label);
            }
            printf("[A4 CPU<->GPU] %-22s | mt=%u coh=%d cached=%d | 12 iters (adv+rand+partial) | 0 diffs | avg=%.3f ms\n",
                   label, src.mt, int(src.coherent), int(src.cached), total_ms / 12.0);
            rvk.free_buf(src);
            rvk.free_buf(dst);
        };
        run_cpu_gpu_mode("coherent_cached",
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);
        run_cpu_gpu_mode("noncoherent_cached",
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);

        // ===== PART 2: ALL 7 CROSS-DEVICE DIRECTIONS + 36x RING WRAPAROUND + CANARIES + RESIZE + HTP RESTART =====
        QnnSingleGraph qnn;
        qnn.open(bundle, "g_320");

        universal_teacher::UniversalTeacherEngine eng(bundle / qnn.weightsFile, true);
        eng.configure(640, 360);
        returnal_fast::ThreadPool pool(4);

        ComPtr<ID3D11Device> d3d11;
        ComPtr<ID3D11DeviceContext> ctx11;
        check(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &d3d11, nullptr, &ctx11)),
            "D3D11CreateDevice");

        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HexEnA4CoherencyStressWnd";
        RegisterClassExW(&wc);
        HWND hw = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"A4",
                                  WS_POPUP, 0, 0, 640, 360, nullptr, nullptr, wc.hInstance, nullptr);
        check(hw != nullptr, "CreateWindowExW");

        auto run_round_trip_epoch = [&](int epoch, int W, int H, int iters) {
            qnn_ion_shm::IonSharedManager ion;
            check(ion.init(qnn.api, qnn.context), "ion.init");

            const size_t align = std::max<size_t>(size_t(rvk.hostAlign), 4096u);
            const size_t inAlloc = ((size_t(qnn.inBytes) + kCanary + align - 1) / align) * align;
            const size_t outAlloc = ((size_t(qnn.outBytes) + kCanary + align - 1) / align) * align;
            const size_t inCanaryOff = inAlloc - kCanary;
            const size_t outCanaryOff = outAlloc - kCanary;

            struct SlotSet {
                uint8_t* inPtr = nullptr; int inFd = -1; Qnn_Tensor_t qIn = QNN_TENSOR_INIT; Qnn_MemHandle_t mhIn = nullptr;
                uint8_t* outPtr = nullptr; int outFd = -1; Qnn_Tensor_t qOut = QNN_TENSOR_INIT; Qnn_MemHandle_t mhOut = nullptr;
                RawVkCoherency::RawBuf vkOutRead;
            };
            std::array<SlotSet, 3> sl{};
            for (int s = 0; s < 3; ++s) {
                sl[s].inPtr = static_cast<uint8_t*>(ion.alloc_ion(inAlloc, &sl[s].inFd));
                sl[s].outPtr = static_cast<uint8_t*>(ion.alloc_ion(outAlloc, &sl[s].outFd));
                check(sl[s].inPtr && sl[s].outPtr, "alloc_ion");
                fill_canary(sl[s].inPtr + inCanaryOff, kCanary, uint8_t(0xC0 + s + epoch * 7));
                fill_canary(sl[s].outPtr + outCanaryOff, kCanary, uint8_t(0xD0 + s + epoch * 7));
                sl[s].qIn = qnn.qIn; sl[s].qOut = qnn.qOut;
                q_ok(ion.register_existing_ion(sl[s].qIn, qnn.inDims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sl[s].inFd, &sl[s].mhIn), "reg in");
                q_ok(ion.register_existing_ion(sl[s].qOut, qnn.outDims.data(), 4, QNN_DATATYPE_UFIXED_POINT_16, sl[s].outFd, &sl[s].mhOut), "reg out");
                sl[s].vkOutRead = rvk.import_ion(sl[s].outPtr, outAlloc);
            }
            // Dedicated GPU verify destination buffer (HTP -> GPU -> CPU verify)
            auto gpuVerifyDst = rvk.alloc_buf(outAlloc,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0);

            hexen::vk_apex::Config cfg{};
            cfg.hdr = true;
            auto vk = hexen::vk_apex::make_vulkan_apex(hw, d3d11.Get(), W, H, 0, 0, qnn.gw, qnn.gh, cfg, true, 2, nullptr, nullptr, {});
            vk->inputWhite = 1.0f;

            AsyncVk::IonLiftSpec ispec{};
            ispec.lift_f16_1024b = eng.lift_weights_f16();
            ispec.noise_f16 = eng.noise_f16();
            ispec.grid_w = uint32_t(qnn.gw); ispec.grid_h = uint32_t(qnn.gh);
            ispec.field_w = uint32_t(qnn.fw); ispec.field_h = uint32_t(qnn.fh);
            ispec.in_scale = eng.in_scale(); ispec.in_zp = float(eng.in_zp());
            ispec.slot_count = 3;
            for (int s = 0; s < 3; ++s) ispec.ion_ptrs[s] = sl[s].inPtr;
            ispec.ion_bytes = qnn.inBytes;
            check(vk->configure_ion_lift(ispec), "configure_ion_lift");
            auto info = vk->ion_memory_info();
            check(info.import_ok && info.host_visible && info.vk_mapped_same_ptr, "ion_memory_info");

            hexen::vk_ion::IonSlotRing ring;
            ring.reset(0);

            std::vector<uint16_t> dummyG(size_t(qnn.gw) * size_t(qnn.gh) * 4u, 0);
            std::vector<uint16_t> cpuIn(qnn.inBytes / 2u);
            std::vector<uint16_t> cpuRefOut(qnn.outBytes / 2u);
            std::vector<uint16_t> gpuReadOut(qnn.outBytes / 2u);
            uint64_t inDiffs = 0, htpCpuDiffs = 0, htpGpuDiffs = 0, canaryBad = 0;

            for (int it = 0; it < iters; ++it) {
                // Inject periodic ring resets to exercise generation-token reuse!
                if (it == iters / 2) ring.reset(0);
                auto tok = ring.acquire_write(1000);
                check(tok.valid(), "ring.acquire_write");
                const int s = tok.slot;

                // Pre-poison ION input & output payload (never touching trailing canaries!)
                std::memset(sl[s].inPtr, (it & 1) ? 0x5A : 0xA5, qnn.inBytes);
                std::memset(sl[s].outPtr, (it & 1) ? 0x3C : 0xC3, qnn.outBytes);

                D3D11_TEXTURE2D_DESC td{};
                td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1;
                td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                std::vector<uint16_t> srcF16(size_t(W) * size_t(H) * 4u);
                const float ph = float(it * 19 + epoch * 37) * 0.13f;
                for (int y = 0; y < H; ++y) {
                    for (int x = 0; x < W; ++x) {
                        const float r = std::clamp(0.15f + 0.70f * std::fabs(std::sin(x * 0.013f + ph)), 0.0f, 1.0f);
                        const float g = std::clamp(0.15f + 0.70f * std::fabs(std::cos(y * 0.017f - ph)), 0.0f, 1.0f);
                        const float b = ((x / 16 + y / 16 + it) & 1) ? 0.82f : 0.14f;
                        auto* d = srcF16.data() + (size_t(y) * size_t(W) + size_t(x)) * 4u;
                        d[0] = f32_to_f16(r); d[1] = f32_to_f16(g); d[2] = f32_to_f16(b); d[3] = f32_to_f16(1.0f);
                    }
                }
                D3D11_SUBRESOURCE_DATA sd{srcF16.data(), UINT(W * 8), 0};
                ComPtr<ID3D11Texture2D> tex;
                check(SUCCEEDED(d3d11->CreateTexture2D(&td, &sd, &tex)), "CreateTexture2D");

                // 1. GPU -> ION input lift
                vk->arm_ion_token(tok, 1.0f, 0.0f, 1.0f, 1.0f, false);
                int cslot = vk->capture(tex.Get(), 0, 0, nullptr, {});
                check(cslot >= 0, "vk capture");
                AsyncVk::Frame f{};
                f.width = W; f.height = H; f.outWidth = W; f.outHeight = H;
                f.action = 0; f.hdr = 1; f.white = 1.0f; f.gridW = qnn.gw; f.gridH = qnn.gh;
                vk->render(f, dummyG.data(), dummyG.data(), uint64_t(it + 1));
                vk->present(nullptr, {}, {}, nullptr, false);
                vk->drain();

                check(ring.commit_ready(tok, 0), "ring.commit_ready");
                int og = -1, owp = 1000;
                auto htpTok = ring.take_for_htp(og, owp);
                check(htpTok.valid() && htpTok.slot == s && htpTok.ring_gen == tok.ring_gen, "ring.take_for_htp");

                // 2. Verify GPU -> CPU input tensor visibility vs CPU NEON lift
                const auto* prx16 = static_cast<const uint16_t*>(vk->completed(cslot));
                check(prx16 != nullptr, "completed(cslot)");
                std::vector<float> prx32(size_t(qnn.gw) * size_t(qnn.gh) * 3u);
                for (size_t i = 0; i < size_t(qnn.gw) * size_t(qnn.gh); ++i) {
                    prx32[i * 3 + 0] = f16_to_f32(prx16[i * 4 + 0]);
                    prx32[i * 3 + 1] = f16_to_f32(prx16[i * 4 + 1]);
                    prx32[i * 3 + 2] = f16_to_f32(prx16[i * 4 + 2]);
                }
                eng.run_front_from_proxy_nocopy(eng.slot(0), prx32, cpuIn.data(), pool);
                const auto* gpuInU16 = reinterpret_cast<const uint16_t*>(sl[s].inPtr);
                for (size_t i = 0; i < cpuIn.size(); ++i) if (gpuInU16[i] != cpuIn[i]) ++inDiffs;

                // 3. GPU -> Hexagon V81 (zero-copy ION input -> ION output)
                q_ok(qnn.api.graphExecute(qnn.graph, &sl[s].qIn, 1, &sl[s].qOut, 1, nullptr, nullptr), "HTP GPU-ION");

                // 4. CPU -> Hexagon V81 reference (RAW clientBuf input -> RAW clientBuf output)
                Qnn_Tensor_t refIn = qnn.qIn; refIn.v1.memType = QNN_TENSORMEMTYPE_RAW; refIn.v1.clientBuf = {cpuIn.data(), qnn.inBytes};
                Qnn_Tensor_t refOut = qnn.qOut; refOut.v1.memType = QNN_TENSORMEMTYPE_RAW; refOut.v1.clientBuf = {cpuRefOut.data(), qnn.outBytes};
                q_ok(qnn.api.graphExecute(qnn.graph, &refIn, 1, &refOut, 1, nullptr, nullptr), "HTP CPU-RAW");

                // 5. Verify Hexagon -> CPU visibility (ION output vs RAW reference)
                const auto* htpOutU16 = reinterpret_cast<const uint16_t*>(sl[s].outPtr);
                for (size_t i = 0; i < cpuRefOut.size(); ++i) if (htpOutU16[i] != cpuRefOut[i]) ++htpCpuDiffs;

                // 6. Verify GPU -> Hexagon -> GPU visibility (Vulkan reads dual-imported ION output directly!)
                std::memset(gpuVerifyDst.mapped, 0xEE, qnn.outBytes);
                rvk.gpu_copy(sl[s].vkOutRead, gpuVerifyDst, 0, qnn.outBytes);
                std::memcpy(gpuReadOut.data(), gpuVerifyDst.mapped, qnn.outBytes);
                for (size_t i = 0; i < cpuRefOut.size(); ++i) if (gpuReadOut[i] != cpuRefOut[i]) ++htpGpuDiffs;

                // 7. Verify trailing 4096 B sentinels untouched
                canaryBad += check_canary(sl[s].inPtr + inCanaryOff, kCanary, uint8_t(0xC0 + s + epoch * 7));
                canaryBad += check_canary(sl[s].outPtr + outCanaryOff, kCanary, uint8_t(0xD0 + s + epoch * 7));

                check(ring.release_htp(htpTok), "ring.release_htp");
            }

            check(ring.all_free(), "ring.all_free");
            printf("[A4 EPOCH %d %dx%d] %d wraparound iters | mt=%u coh=%d | inDiffs=%llu htpCpuDiffs=%llu htpGpuDiffs=%llu canaryBad=%llu\n",
                   epoch, W, H, iters, info.selected_mem_type_index, int(info.host_coherent),
                   (unsigned long long)inDiffs, (unsigned long long)htpCpuDiffs,
                   (unsigned long long)htpGpuDiffs, (unsigned long long)canaryBad);
            check(inDiffs == 0 && htpCpuDiffs == 0 && htpGpuDiffs == 0 && canaryBad == 0, "zero diffs & intact canaries");

            vk.reset();
            rvk.free_buf(gpuVerifyDst);
            for (int s = 0; s < 3; ++s) {
                rvk.free_buf(sl[s].vkOutRead);
                ion.deregister_handle(sl[s].mhIn);
                ion.deregister_handle(sl[s].mhOut);
                ion.free_ion(sl[s].inPtr);
                ion.free_ion(sl[s].outPtr);
            }
        };

        // Epoch 0: 24x wraparound @ 640x360 with mid-stream ring reset
        run_round_trip_epoch(0, 640, 360, 24);
        // Epoch 1: Backend resize + Vulkan restart @ 960x540 (12x wraparound)
        run_round_trip_epoch(1, 960, 540, 12);
        // Epoch 2: Full QNN HTP context tear-down & restart + fresh ION re-import (6x wraparound)
        qnn.close_context();
        qnn.load_context();
        run_round_trip_epoch(2, 640, 360, 6);

        DestroyWindow(hw);
        printf("[vk_coherency_stress] ALL 7 CROSS-DEVICE DIRECTIONS, RESIZE & HTP RESTART PASSED (42 wraparound iters, 0 diffs)\n");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "FATAL: %s\n", ex.what());
        return 1;
    }
}
