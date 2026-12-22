#pragma once

// Zero-Copy FastRPC Cached ION Shared Memory Helper for Hexagon V81 (Windows 11 ARM64).
// Dynamically binds the OS NPU DriverStore's already-loaded libcdsprpc.dll (after QNN context creation),
// allocates hardware-coherent CPU-cached ION buffers (heap=25, flags=1 -> ~22.5 GB/s write / 30.2 GB/s read),
// and registers them with QNN via QnnMem_register (QNN_MEM_TYPE_ION -> QNN_TENSORMEMTYPE_MEMHANDLE).
// Eliminates FastRPC host<->CDSP marshaling copies (-0.10 to -0.54 ms per 1x pass, -0.25 to -1.07 ms per 2x pass)
// with 100% bit-exact outputs and automatic graceful fallback to QNN_TENSORMEMTYPE_RAW if unavailable.

#include <windows.h>
#include <QnnInterface.h>
#include <QnnMem.h>
#if __has_include("HTP/QnnHtpMem.h")
#include <HTP/QnnHtpMem.h>
#define HEXEN_HAS_QNN_HTP_MEM_H 1
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <vector>

namespace qnn_ion_shm {

struct IonRegBuf {
    void* ptr = nullptr;
    size_t bytes = 0;
    int fd = -1;
    Qnn_MemHandle_t handle = nullptr;
    bool owns_alloc = true;
};

class IonSharedManager {
public:
    IonSharedManager() = default;
    ~IonSharedManager() { release(); }

    IonSharedManager(const IonSharedManager&) = delete;
    IonSharedManager& operator=(const IonSharedManager&) = delete;

    bool init(const QNN_INTERFACE_VER_TYPE& api, Qnn_ContextHandle_t ctx) {
        api_ = api;
        ctx_ = ctx;
        if (!api_.memRegister || !api_.memDeRegister || !ctx_) return false;

        // Only bind the driver already loaded by QNN. No search or fallback DLL.
        HMODULE rpc = GetModuleHandleW(L"libcdsprpc.dll");
        if (!rpc) return false;
        wchar_t module[32768], system[32768];
        DWORD m = GetModuleFileNameW(rpc, module, std::size(module));
        UINT n = GetSystemDirectoryW(system, std::size(system));
        if (!m || m >= std::size(module) || !n || n >= std::size(system)) return false;
        namespace fs = std::filesystem;
        std::error_code ec;
        auto path = fs::canonical(module, ec);
        if (ec || _wcsicmp(path.filename().c_str(), L"libcdsprpc.dll")) return false;
        const auto store = fs::path(system) / "DriverStore" / "FileRepository";
        if (!fs::equivalent(path.parent_path().parent_path(), store, ec)) return false;

        rpcmem_init_   = reinterpret_cast<fn_init_t>(GetProcAddress(rpc, "rpcmem_init"));
        rpcmem_alloc_  = reinterpret_cast<fn_alloc_t>(GetProcAddress(rpc, "rpcmem_alloc"));
        rpcmem_alloc2_ = reinterpret_cast<fn_alloc2_t>(GetProcAddress(rpc, "rpcmem_alloc2"));
        rpcmem_free_   = reinterpret_cast<fn_free_t>(GetProcAddress(rpc, "rpcmem_free"));
        rpcmem_to_fd_  = reinterpret_cast<fn_to_fd_t>(GetProcAddress(rpc, "rpcmem_to_fd"));
        if ((!rpcmem_alloc2_ && !rpcmem_alloc_) || !rpcmem_free_ || !rpcmem_to_fd_) return false;
        if (rpcmem_init_) rpcmem_init_();

        // Probe working ION system heap ID once (25 = RPCMEM_HEAP_ID_SYSTEM on Qualcomm CDSP)
        for (int hid : {25, 0, -1, 22}) {
            void* p = raw_alloc(hid, 4096);
            if (p) {
                int f = rpcmem_to_fd_(p);
                rpcmem_free_(p);
                if (f >= 0) {
                    heap_id_ = hid;
                    available_ = true;
                    return true;
                }
            }
        }
        return false;
    }

    bool available() const { return available_; }
    int heap_id() const { return heap_id_; }

    void* alloc_ion(size_t byte_size, int* out_fd) {
        if (!available_ || byte_size == 0) return nullptr;
        void* p = raw_alloc(heap_id_, byte_size);
        if (!p) return nullptr;
        int fd = rpcmem_to_fd_(p);
        if (fd < 0) {
            rpcmem_free_(p);
            return nullptr;
        }
        std::memset(p, 0, byte_size);
        if (out_fd) *out_fd = fd;
        return p;
    }

    void free_ion(void* ptr) const {
        if (ptr && rpcmem_free_) rpcmem_free_(ptr);
    }

    Qnn_ErrorHandle_t register_existing_ion(Qnn_Tensor_t& tensor, const uint32_t* dims, uint32_t rank,
                                            Qnn_DataType_t dtype, int fd, Qnn_MemHandle_t* out_handle = nullptr) {
        if (!available_ || fd < 0) return QNN_MEM_ERROR_INVALID_ARGUMENT;
        std::vector<uint32_t> dcopy(dims, dims + rank);
        Qnn_MemDescriptor_t md = QNN_MEM_DESCRIPTOR_INIT;
        md.memShape = {rank, dcopy.data(), nullptr};
        md.dataType = dtype;
        md.memType = QNN_MEM_TYPE_ION;
        md.ionInfo.fd = fd;
        Qnn_MemHandle_t mh = nullptr;
        Qnn_ErrorHandle_t err = api_.memRegister(ctx_, &md, 1, &mh);
        if (out_handle) *out_handle = mh;
        if (err != QNN_SUCCESS || !mh) return err ? err : QNN_MEM_ERROR_MAPPING;
        tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        tensor.v1.memHandle = mh;
        bufs_.push_back(IonRegBuf{nullptr, 0, fd, mh, false});
        return QNN_SUCCESS;
    }

#ifdef HEXEN_HAS_QNN_HTP_MEM_H
    Qnn_ErrorHandle_t register_shared_buffer_offset(Qnn_Tensor_t& tensor, const uint32_t* dims, uint32_t rank,
                                                    Qnn_DataType_t dtype, int fd, uint64_t offset, uint64_t total_size,
                                                    Qnn_MemHandle_t* out_handle = nullptr) {
        if (!available_ || fd < 0 || total_size == 0) return QNN_MEM_ERROR_INVALID_ARGUMENT;
        QnnMemHtp_Descriptor_t htp_desc{};
        htp_desc.type = QNN_HTP_MEM_SHARED_BUFFER;
        htp_desc.size = total_size;
        htp_desc.sharedBufferConfig.fd = fd;
        htp_desc.sharedBufferConfig.offset = offset;
        std::vector<uint32_t> dcopy(dims, dims + rank);
        Qnn_MemDescriptor_t md = QNN_MEM_DESCRIPTOR_INIT;
        md.memShape = {rank, dcopy.data(), nullptr};
        md.dataType = dtype;
        md.memType = QNN_MEM_TYPE_CUSTOM;
        md.customInfo = &htp_desc;
        Qnn_MemHandle_t mh = nullptr;
        Qnn_ErrorHandle_t err = api_.memRegister(ctx_, &md, 1, &mh);
        if (out_handle) *out_handle = mh;
        if (err != QNN_SUCCESS || !mh) return err ? err : QNN_MEM_ERROR_MAPPING;
        tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        tensor.v1.memHandle = mh;
        bufs_.push_back(IonRegBuf{nullptr, 0, fd, mh, false});
        return QNN_SUCCESS;
    }
#endif

    void deregister_handle(Qnn_MemHandle_t mh) {
        if (!mh) return;
        if (api_.memDeRegister) api_.memDeRegister(&mh, 1);
        for (auto it = bufs_.begin(); it != bufs_.end(); ++it) {
            if (it->handle == mh) {
                if (it->owns_alloc && it->ptr && rpcmem_free_) rpcmem_free_(it->ptr);
                bufs_.erase(it);
                break;
            }
        }
    }

    // Allocate a zeroed CPU-cached ION buffer and register it as a QNN_TENSORMEMTYPE_MEMHANDLE tensor.
    // On success, mutates `tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE` and `tensor.v1.memHandle`,
    // and returns the direct CPU pointer (or nullptr on fallback).
    void* register_tensor(Qnn_Tensor_t& tensor, const uint32_t* dims, uint32_t rank,
                          Qnn_DataType_t dtype, size_t byte_size) {
        if (!available_ || byte_size == 0) return nullptr;
        void* p = raw_alloc(heap_id_, byte_size);
        if (!p) return nullptr;
        int fd = rpcmem_to_fd_(p);
        if (fd < 0) {
            rpcmem_free_(p);
            return nullptr;
        }
        std::memset(p, 0, byte_size);

        std::vector<uint32_t> dcopy(dims, dims + rank);
        Qnn_MemDescriptor_t md = QNN_MEM_DESCRIPTOR_INIT;
        md.memShape = {rank, dcopy.data(), nullptr};
        md.dataType = dtype;
        md.memType = QNN_MEM_TYPE_ION;
        md.ionInfo.fd = fd;

        Qnn_MemHandle_t mh = nullptr;
        if (api_.memRegister(ctx_, &md, 1, &mh) != QNN_SUCCESS || !mh) {
            rpcmem_free_(p);
            return nullptr;
        }

        tensor.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        tensor.v1.memHandle = mh;
        bufs_.push_back(IonRegBuf{p, byte_size, fd, mh, true});
        return p;
    }

    // Must be called BEFORE api.contextFree(ctx)
    void release() {
        if (!bufs_.empty() && api_.memDeRegister) {
            std::vector<Qnn_MemHandle_t> handles;
            handles.reserve(bufs_.size());
            for (const auto& b : bufs_) {
                if (b.handle) handles.push_back(b.handle);
            }
            if (!handles.empty()) {
                api_.memDeRegister(handles.data(), uint32_t(handles.size()));
            }
        }
        if (rpcmem_free_) {
            for (const auto& b : bufs_) {
                if (b.owns_alloc && b.ptr) rpcmem_free_(b.ptr);
            }
        }
        bufs_.clear();
        available_ = false;
    }

    size_t registered_count() const { return bufs_.size(); }

private:
    using fn_init_t   = void (*)();
    using fn_alloc_t  = void* (*)(int, uint32_t, int);
    using fn_alloc2_t = void* (*)(int, uint32_t, size_t);
    using fn_free_t   = void (*)(void*);
    using fn_to_fd_t  = int (*)(void*);

    void* raw_alloc(int hid, size_t sz) const {
        constexpr uint32_t kRpcMemDefaultFlags = 1u; // ION_FLAG_CACHED (hardware-coherent on Oryon/CDSP)
        if (rpcmem_alloc2_) return rpcmem_alloc2_(hid, kRpcMemDefaultFlags, sz);
        if (rpcmem_alloc_)  return rpcmem_alloc_(hid, kRpcMemDefaultFlags, static_cast<int>(sz));
        return nullptr;
    }

    QNN_INTERFACE_VER_TYPE api_{};
    Qnn_ContextHandle_t ctx_ = nullptr;
    fn_init_t rpcmem_init_ = nullptr;
    fn_alloc_t rpcmem_alloc_ = nullptr;
    fn_alloc2_t rpcmem_alloc2_ = nullptr;
    fn_free_t rpcmem_free_ = nullptr;
    fn_to_fd_t rpcmem_to_fd_ = nullptr;
    int heap_id_ = 25;
    bool available_ = false;
    std::vector<IonRegBuf> bufs_;
};

} // namespace qnn_ion_shm
