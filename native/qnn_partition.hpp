#pragma once
// Optional, explicitly named subgraphs within a single unified context.
// No edges are registered for ordinary one-graph slots.
#include <array>
#include <cmath>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

class QnnPartition {
    struct Step {
        std::string name;
        Qnn_GraphHandle_t graph = nullptr;
        std::vector<Qnn_Tensor_t> inputs, outputs;
        bool found = false;
    };
    struct Desc {
        std::string name;
        std::array<uint32_t,4> dims;
    };
    std::vector<Step> steps_;
    std::deque<Desc> storage_;
    std::deque<std::vector<uint8_t>> raw_storage_;
    bool raw_mode_ = false;
    bool b640_ = false;
    bool allow_u8_edges_ = false;
    size_t logical_edge_bytes_ = 0;
    size_t allocated_ion_bytes_ = 0;
    size_t reused_ion_slots_ = 0;

    template<class T>
    Qnn_Tensor_t own(const T& src, Qnn_TensorType_t type) {
        if (!src.name || !*src.name || src.rank != 4 || !src.dimensions || src.dimensions[0] != 1 ||
            !src.dimensions[1] || !src.dimensions[2] || !src.dimensions[3] ||
            src.quantizeParams.quantizationEncoding != QNN_QUANTIZATION_ENCODING_SCALE_OFFSET)
            throw std::runtime_error("Invalid partition edge descriptor");
        const float scale = src.quantizeParams.scaleOffsetEncoding.scale;
        const bool ok_u8 = (src.dataType == QNN_DATATYPE_UFIXED_POINT_8) &&
            (b640_
                 ? (!std::strcmp(src.name, "b29_end") && src.dimensions[1] == 180 &&
                    src.dimensions[2] == 320 && src.dimensions[3] == 32)
                 : allow_u8_edges_);
        if (!std::isfinite(scale) || scale <= 0 ||
            (src.dataType != QNN_DATATYPE_UFIXED_POINT_16 && !ok_u8))
            throw std::runtime_error("Unsupported partition edge type, shape or quantization");
        auto& d = storage_.emplace_back();
        d.name = src.name;
        std::copy_n(src.dimensions,4,d.dims.begin());
        Qnn_Tensor_t t = QNN_TENSOR_INIT;
        t.v1.name = d.name.c_str();
        t.v1.id = src.id;
        t.v1.type = type;
        t.v1.dataType = src.dataType;
        t.v1.rank = 4;
        t.v1.dimensions = d.dims.data();
        t.v1.quantizeParams = src.quantizeParams;
        t.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
        return t;
    }
    Qnn_Tensor_t take(const Qnn_Tensor_t& t, Qnn_TensorType_t type) {
        if (t.version == QNN_TENSOR_VERSION_1) return own(t.v1,type);
        if (t.version == QNN_TENSOR_VERSION_2) return own(t.v2,type);
        throw std::runtime_error("Unknown partition tensor version");
    }
    static void connect(Qnn_Tensor_t& dest, const Qnn_Tensor_t& src) {
        auto& a = dest.v1;
        const auto& b = src.v1;
        const auto& x = a.quantizeParams.scaleOffsetEncoding;
        const auto& y = b.quantizeParams.scaleOffsetEncoding;
        if (std::strcmp(a.name,b.name) || a.dataType!=b.dataType || a.rank!=b.rank ||
            !std::equal(a.dimensions,a.dimensions+a.rank,b.dimensions) ||
            x.offset!=y.offset || std::abs(x.scale-y.scale)>1e-6f*std::abs(y.scale))
            throw std::runtime_error("Incompatible partition edge");
        if (b.memType == QNN_TENSORMEMTYPE_MEMHANDLE) {
            if (!b.memHandle) throw std::runtime_error("Incompatible partition edge");
            a.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
            a.memHandle = b.memHandle;
        } else if (b.memType == QNN_TENSORMEMTYPE_RAW) {
            if (!b.clientBuf.data || !b.clientBuf.dataSize) throw std::runtime_error("Incompatible partition edge");
            a.memType = QNN_TENSORMEMTYPE_RAW;
            a.clientBuf = b.clientBuf;
        } else {
            throw std::runtime_error("Incompatible partition edge");
        }
    }

public:
    explicit QnnPartition(const std::vector<std::string>& names, const std::string& schedule = {}) {
        const bool is_b640_sched = (schedule == "partition-b640-wide" || schedule == "partition-b640-exit");
        const bool is_generic_sched = !is_b640_sched && schedule.rfind("partition-", 0) == 0;
        b640_ = is_b640_sched || (!schedule.empty() && !is_generic_sched);
        allow_u8_edges_ = is_generic_sched;
        if (b640_) {
            const bool wide = schedule == "partition-b640-wide";
            if ((!wide && schedule != "partition-b640-exit") ||
                names.size() != (wide ? 3u : 2u) || names[0] != "part0" || names[1] != "part1" ||
                (wide && names[2] != "part2"))
                throw std::runtime_error("Unrecognized B640 partition");
        }
        if (names.size()<2 || names.size()>32) throw std::runtime_error("Bad partition length");
        for (const auto& name:names) {
            if (name.empty() || std::any_of(steps_.begin(),steps_.end(),[&](const auto& s){return s.name==name;}))
                throw std::runtime_error("Invalid partition graph name");
            steps_.push_back(Step{name});
        }
    }
    void inspect(const char* name, Qnn_Tensor_t* ins, uint32_t ni, Qnn_Tensor_t* outs, uint32_t no) {
        for (auto& s:steps_) if (name && s.name==name) {
            if (s.found || !ni || !no || !ins || !outs) throw std::runtime_error("Bad partition I/O");
            for (uint32_t i=0;i<ni;++i) s.inputs.push_back(take(ins[i],QNN_TENSOR_TYPE_APP_WRITE));
            for (uint32_t i=0;i<no;++i) s.outputs.push_back(take(outs[i],QNN_TENSOR_TYPE_APP_READ));
            s.found=true;
        }
    }
    Qnn_GraphHandle_t retrieve(QNN_INTERFACE_VER_TYPE& api, Qnn_ContextHandle_t ctx) {
        for (auto& s:steps_) {
            if (!s.found || api.graphRetrieve(ctx,s.name.c_str(),&s.graph)!=QNN_SUCCESS)
                throw std::runtime_error("Missing partition graph: "+s.name);
        }
        return steps_.front().graph;
    }
    size_t stage_count() const { return steps_.size(); }
    size_t logical_edge_bytes() const { return logical_edge_bytes_; }
    size_t allocated_ion_bytes() const { return allocated_ion_bytes_; }
    size_t reused_ion_slots() const { return reused_ion_slots_; }
    bool is_raw_mode() const { return raw_mode_; }

    // Graceful non-ION fallback (e.g. older Snapdragon X / V73 drivers lacking FastRPC ION heap 25):
    // allocates reusable host RAW client buffers for cross-stage edges while caller binds ext_in/ext_out.
    void bind_raw() {
        struct RawSlot {
            std::array<uint32_t, 4> dims;
            Qnn_DataType_t dtype;
            uint8_t* ptr;
            size_t bytes;
            size_t busy_until_stage;
        };
        raw_storage_.clear();
        raw_mode_ = true;
        std::unordered_map<std::string, Qnn_Tensor_t*> edges;
        std::unordered_map<std::string, size_t> readers;
        std::unordered_map<std::string, size_t> last_consumer_stage;
        std::vector<RawSlot> raw_pool;
        logical_edge_bytes_ = 0;
        allocated_ion_bytes_ = 0;
        reused_ion_slots_ = 0;
        if (steps_.front().inputs.size() != 1 || steps_.back().outputs.size() != 1)
            throw std::runtime_error("Unexpected external partition boundaries");
        for (size_t si = 1; si < steps_.size(); ++si) {
            for (const auto& t : steps_[si].inputs) last_consumer_stage[t.v1.name] = si;
        }
        for (size_t si = 0; si < steps_.size(); ++si) {
            auto& s = steps_[si];
            for (auto& t : s.inputs) {
                if (si == 0) {
                    t.v1.memType = QNN_TENSORMEMTYPE_RAW;
                    t.v1.clientBuf = {nullptr, 0u};
                } else {
                    connect(t, *edges.at(t.v1.name));
                    ++readers[t.v1.name];
                }
            }
            for (auto& t : s.outputs) {
                if (si + 1 == steps_.size()) {
                    t.v1.memType = QNN_TENSORMEMTYPE_RAW;
                    t.v1.clientBuf = {nullptr, 0u};
                    continue;
                }
                if (!edges.emplace(t.v1.name, &t).second) throw std::runtime_error("Duplicate edge producer");
                const auto lcit = last_consumer_stage.find(t.v1.name);
                if (lcit == last_consumer_stage.end() || lcit->second <= si)
                    throw std::runtime_error("Unused partition edge");
                size_t bytes = t.v1.dataType == QNN_DATATYPE_UFIXED_POINT_8 ? sizeof(uint8_t) : sizeof(uint16_t);
                std::array<uint32_t, 4> dims{};
                for (unsigned i = 0; i < 4; ++i) {
                    const size_t n = t.v1.dimensions[i];
                    if (!n || n > (64u << 20) / bytes) throw std::runtime_error("Oversized partition edge");
                    dims[i] = t.v1.dimensions[i];
                    bytes *= n;
                }
                logical_edge_bytes_ += bytes;
                bool reused = false;
                for (auto& slot : raw_pool) {
                    if (slot.busy_until_stage < si && slot.dtype == t.v1.dataType && slot.dims == dims) {
                        t.v1.memType = QNN_TENSORMEMTYPE_RAW;
                        t.v1.clientBuf = {slot.ptr, uint32_t(slot.bytes)};
                        slot.busy_until_stage = lcit->second;
                        ++reused_ion_slots_;
                        reused = true;
                        break;
                    }
                }
                if (!reused) {
                    allocated_ion_bytes_ += bytes;
                    if (allocated_ion_bytes_ > (256u << 20))
                        throw std::runtime_error("Cannot allocate partition RAW edge");
                    auto& buf = raw_storage_.emplace_back(bytes, 0);
                    t.v1.memType = QNN_TENSORMEMTYPE_RAW;
                    t.v1.clientBuf = {buf.data(), uint32_t(bytes)};
                    raw_pool.push_back(RawSlot{dims, t.v1.dataType, buf.data(), bytes, lcit->second});
                }
            }
        }
        if (edges.size() != readers.size()) throw std::runtime_error("Unused partition edge");
    }

    void bind(qnn_ion_shm::IonSharedManager& ion, const Qnn_Tensor_t& input, const Qnn_Tensor_t& output) {
        raw_storage_.clear();
        raw_mode_ = false;
        struct IonSlot {
            std::array<uint32_t, 4> dims;
            Qnn_DataType_t dtype;
            Qnn_MemHandle_t handle;
            size_t bytes;
            size_t busy_until_stage;
        };
        std::unordered_map<std::string,Qnn_Tensor_t*> edges;
        std::unordered_map<std::string,size_t> readers;
        std::unordered_map<std::string,size_t> last_consumer_stage;
        std::vector<IonSlot> ion_pool;
        std::vector<Qnn_MemHandle_t> newly_registered;
        logical_edge_bytes_ = 0;
        allocated_ion_bytes_ = 0;
        reused_ion_slots_ = 0;
        try {
            if (steps_.front().inputs.size()!=1 || steps_.back().outputs.size()!=1)
                throw std::runtime_error("Unexpected external partition boundaries");
            if (b640_) {
                // Both schedules feed the same final U16 skip and U8 half grid.
                const bool wide=steps_.size()==3;
                const auto edge = [](const Qnn_Tensor_t& t, const char* name, Qnn_DataType_t dtype) {
                    return !std::strcmp(t.v1.name,name) && t.v1.dataType==dtype;
                };
                const auto& first=steps_.front();
                const auto& last=steps_.back();
                if (first.outputs.size()!=(wide?1u:2u) || last.inputs.size()!=2 ||
                    !edge(first.inputs[0],"b0_in",QNN_DATATYPE_UFIXED_POINT_16) ||
                    !edge(last.outputs[0],"b30_end",QNN_DATATYPE_UFIXED_POINT_16) ||
                    !edge(last.inputs[0],"b00_end",QNN_DATATYPE_UFIXED_POINT_16) ||
                    !edge(last.inputs[1],"b29_end",QNN_DATATYPE_UFIXED_POINT_8) ||
                    (wide && (steps_[1].inputs.size()!=1 || steps_[1].outputs.size()!=1 ||
                              !edge(steps_[1].inputs[0],"b00_end",QNN_DATATYPE_UFIXED_POINT_16))))
                    throw std::runtime_error("Unexpected B640 handoff");
            }
            // Pre-pass: compute each cross-stage edge's last consumer stage so dead
            // (dims, dtype) ION slots can be safely recycled across non-overlapping stages.
            for (size_t si = 1; si < steps_.size(); ++si) {
                for (const auto& t : steps_[si].inputs) {
                    last_consumer_stage[t.v1.name] = si;
                }
            }
            for (size_t si = 0; si < steps_.size(); ++si) {
                auto& s = steps_[si];
                for (auto& t:s.inputs) {
                    if (si == 0) connect(t,input);
                    else {
                        connect(t,*edges.at(t.v1.name));
                        ++readers[t.v1.name];
                    }
                }
                for (auto& t:s.outputs) {
                    if (si + 1 == steps_.size()) {
                        connect(t,output);
                        continue;
                    }
                    if (!edges.emplace(t.v1.name,&t).second) throw std::runtime_error("Duplicate edge producer");
                    const auto lcit = last_consumer_stage.find(t.v1.name);
                    if (lcit == last_consumer_stage.end() || lcit->second <= si)
                        throw std::runtime_error("Unused partition edge");
                    size_t bytes=t.v1.dataType==QNN_DATATYPE_UFIXED_POINT_8 ? sizeof(uint8_t) : sizeof(uint16_t);
                    std::array<uint32_t, 4> dims{};
                    for (unsigned i=0;i<4;++i) {
                        const size_t n=t.v1.dimensions[i];
                        if (!n || n>(64u<<20)/bytes) throw std::runtime_error("Oversized partition edge");
                        dims[i] = t.v1.dimensions[i];
                        bytes*=n;
                    }
                    logical_edge_bytes_ += bytes;
                    // Dragonfly pipeline.mojo-style slot reuse: recycle a registered ION handle whose
                    // previous consumers all completed strictly before stage `si` begins executing.
                    bool reused = false;
                    for (auto& slot : ion_pool) {
                        if (slot.busy_until_stage < si && slot.dtype == t.v1.dataType && slot.dims == dims) {
                            t.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
                            t.v1.memHandle = slot.handle;
                            slot.busy_until_stage = lcit->second;
                            ++reused_ion_slots_;
                            reused = true;
                            break;
                        }
                    }
                    if (!reused) {
                        allocated_ion_bytes_ += bytes;
                        if (allocated_ion_bytes_ > (256u<<20) ||
                            !ion.register_tensor(t,t.v1.dimensions,4,t.v1.dataType,bytes))
                            throw std::runtime_error("Cannot allocate partition ION edge");
                        newly_registered.push_back(t.v1.memHandle);
                        ion_pool.push_back(IonSlot{dims, t.v1.dataType, t.v1.memHandle, bytes, lcit->second});
                    }
                }
            }
            if (edges.size()!=readers.size()) throw std::runtime_error("Unused partition edge");
        } catch (...) {
            // Release all partial edge registrations on failure before throwing so callers
            // can fall back cleanly to bind_raw() without leaking ION allocations/handles.
            for (const Qnn_MemHandle_t mh : newly_registered) {
                ion.deregister_handle(mh);
            }
            for (auto& s : steps_) {
                for (auto& t : s.inputs) {
                    t.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
                    t.v1.memHandle = nullptr;
                }
                for (auto& t : s.outputs) {
                    t.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
                    t.v1.memHandle = nullptr;
                }
            }
            logical_edge_bytes_ = 0;
            allocated_ion_bytes_ = 0;
            reused_ion_slots_ = 0;
            raw_mode_ = false;
            throw;
        }
    }
    template <class AbortPred>
    Qnn_ErrorHandle_t execute_abortable(QNN_INTERFACE_VER_TYPE& api,
                                        AbortPred&& should_abort,
                                        bool* out_aborted = nullptr,
                                        size_t* out_stages_executed = nullptr,
                                        const Qnn_Tensor_t* ext_in = nullptr,
                                        const Qnn_Tensor_t* ext_out = nullptr) {
        if (out_aborted) *out_aborted = false;
        if (raw_mode_) {
            if (!ext_in || !ext_out) return QNN_COMMON_ERROR_INVALID_ARGUMENT;
            auto bind_ext = [](Qnn_Tensor_t& dst, const Qnn_Tensor_t& src) {
                if (src.v1.memType == QNN_TENSORMEMTYPE_MEMHANDLE) {
                    dst.v1.memType = QNN_TENSORMEMTYPE_MEMHANDLE;
                    dst.v1.memHandle = src.v1.memHandle;
                } else {
                    dst.v1.memType = QNN_TENSORMEMTYPE_RAW;
                    dst.v1.clientBuf = src.v1.clientBuf;
                }
            };
            bind_ext(steps_.front().inputs[0], *ext_in);
            bind_ext(steps_.back().outputs[0], *ext_out);
        }
        size_t ran = 0;
        for (size_t si = 0; si < steps_.size(); ++si) {
            if (si > 0 && should_abort()) {
                if (out_aborted) *out_aborted = true;
                if (out_stages_executed) *out_stages_executed = ran;
                return QNN_SUCCESS;
            }
            auto& s = steps_[si];
            const auto rc = api.graphExecute(s.graph, s.inputs.data(), uint32_t(s.inputs.size()),
                                             s.outputs.data(), uint32_t(s.outputs.size()), nullptr, nullptr);
            ++ran;
            if (rc != QNN_SUCCESS) {
                if (out_stages_executed) *out_stages_executed = ran;
                return rc;
            }
        }
        if (out_stages_executed) *out_stages_executed = ran;
        return QNN_SUCCESS;
    }
    Qnn_ErrorHandle_t execute(QNN_INTERFACE_VER_TYPE& api,
                              const Qnn_Tensor_t* ext_in = nullptr,
                              const Qnn_Tensor_t* ext_out = nullptr) {
        return execute_abortable(api, []() { return false; }, nullptr, nullptr, ext_in, ext_out);
    }
};
