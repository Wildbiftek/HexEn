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

enum class SlotState {
    Free = 0,
    GpuWriting = 1,
    HtpReady = 2,
    HtpRunning = 3,
    DisplayReading = 4,
    TimedOut = 5,
};

struct RingSlot {
    uint64_t frame_id = 0;
    uint64_t generation = 0;
    SlotState state = SlotState::Free;
    uint32_t reader_count = 0;
    uint64_t acquire_fence = 0;
    uint64_t release_fence = 0;
    bool stale = false;
};

// Bounded explicit GPU -> HTP -> Display slot-ring state machine.
// Enforces DroidDeck-style ownership: no premature reuse while readers or timed-out
// accelerator work hold a slot, timeout NEVER masquerades as completion, and stale
// generation results are discarded cleanly on resize or HTP restart.
template <size_t N = 3>
class ExplicitSlotRing {
public:
    static_assert(N >= 2, "Ring requires at least 2 slots");

    explicit ExplicitSlotRing(uint64_t initial_generation = 1) : generation_(initial_generation) {
        reset(initial_generation);
    }

    uint64_t generation() const { return generation_; }
    size_t capacity() const { return N; }
    const RingSlot& slot(size_t idx) const { return slots_.at(idx); }

    void reset(uint64_t new_generation) {
        generation_ = new_generation;
        cursor_ = 0;
        for (auto& s : slots_) {
            s = RingSlot{};
            s.generation = new_generation;
        }
    }

    // On resize or soft reset while an accelerator or display reader still holds a slot,
    // advance generation so in-flight completions are marked stale rather than overwriting free state.
    void bump_generation() {
        ++generation_;
        for (auto& s : slots_) {
            if (s.state == SlotState::HtpReady) {
                s = RingSlot{};
                s.generation = generation_;
            } else if (s.state != SlotState::Free) {
                s.stale = true;
            }
        }
    }

    // Acquire a writable GPU slot, advancing cursor. Returns -1 if all slots are busy/held/timed-out.
    int acquire_writable() {
        for (size_t step = 0; step < N; ++step) {
            size_t idx = (cursor_ + step) % N;
            auto& s = slots_[idx];
            if (s.state == SlotState::Free && s.reader_count == 0) {
                s.frame_id = 0;
                s.generation = generation_;
                s.state = SlotState::GpuWriting;
                s.acquire_fence = 0;
                s.release_fence = 0;
                s.stale = false;
                cursor_ = (idx + 1) % N;
                return int(idx);
            }
        }
        return -1;
    }

    bool mark_gpu_complete(size_t idx, uint64_t frame_id, uint64_t gen, uint64_t acquire_fence, bool timed_out) {
        if (idx >= N) return false;
        auto& s = slots_[idx];
        if (s.state != SlotState::GpuWriting) return false;
        if (timed_out) {
            s.state = SlotState::TimedOut;
            return false;
        }
        if (s.stale || gen != generation_) {
            s = RingSlot{};
            s.generation = generation_;
            return false;
        }
        s.frame_id = frame_id;
        s.acquire_fence = acquire_fence;
        s.state = SlotState::HtpReady;
        return true;
    }

    // Claim newest HtpReady slot for current generation.
    int claim_newest_for_htp() {
        int best = -1;
        uint64_t best_frame = 0;
        for (size_t i = 0; i < N; ++i) {
            const auto& s = slots_[i];
            if (s.state == SlotState::HtpReady && !s.stale && s.generation == generation_) {
                if (best < 0 || s.frame_id > best_frame) {
                    best = int(i);
                    best_frame = s.frame_id;
                }
            }
        }
        if (best >= 0) slots_[size_t(best)].state = SlotState::HtpRunning;
        return best;
    }

    bool complete_htp(size_t idx, uint64_t gen, uint64_t release_fence, bool timed_out) {
        if (idx >= N) return false;
        auto& s = slots_[idx];
        if (s.state != SlotState::HtpRunning) return false;
        if (timed_out) {
            s.state = SlotState::TimedOut;
            return false;
        }
        if (s.stale || gen != generation_ || s.generation != generation_) {
            if (s.reader_count == 0) {
                s = RingSlot{};
                s.generation = generation_;
            }
            return false;
        }
        s.release_fence = release_fence;
        s.state = SlotState::DisplayReading;
        return true;
    }

    // Acknowledge late completion of a timed-out job once fence/reset finishes.
    void recover_timed_out(size_t idx) {
        if (idx >= N) return;
        auto& s = slots_[idx];
        if (s.state == SlotState::TimedOut && s.reader_count == 0) {
            s = RingSlot{};
            s.generation = generation_;
        }
    }

    bool begin_display_read(size_t idx, uint64_t gen) {
        if (idx >= N) return false;
        auto& s = slots_[idx];
        if (s.state != SlotState::DisplayReading || s.stale || gen != generation_) return false;
        ++s.reader_count;
        return true;
    }

    void end_display_read(size_t idx) {
        if (idx >= N) return;
        auto& s = slots_[idx];
        if (s.reader_count > 0) --s.reader_count;
        if (s.reader_count == 0 && s.state == SlotState::DisplayReading) {
            s = RingSlot{};
            s.generation = generation_;
        }
    }

private:
    std::array<RingSlot, N> slots_{};
    uint64_t generation_ = 1;
    size_t cursor_ = 0;
};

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
