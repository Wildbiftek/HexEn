#pragma once
// Timed trials only. No CPU wait or forced query flush. The optional
// dispatch control adds one timestamp-only list ahead of source checkout.
// The capture fence witness includes its CPU wake latency. DX11 ticks are
// useful only for duration; never assume DX11 and DX12 share a clock origin.
struct Dx12QueueTrace {
    // The proxy may run on another engine. Never use direct-queue
    // calibration for compute ticks or resolve across command queues.
    struct AsyncClock {
        ComPtr<ID3D12QueryHeap> heap;
        ComPtr<ID3D12Resource> result;
        UINT64 *ticks=nullptr,hz=0,gpu=0,cpu=0;
    } async;
    struct Sample {
        bool resolve=false;
        double begin=0, submit=0, second=0, present=0, probe=0, copy_submit=0;
        UINT64 gpu=0, cpu=0, async_gpu=0, async_cpu=0;
    };
    struct Slot {
        Sample sample;
        HANDLE event=nullptr;
        std::unique_ptr<hexen::CompletionProbe> witness;
        ComPtr<ID3D11Query> disjoint, before, after;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> marker;
        ~Slot() {
            witness.reset();
            if (event) CloseHandle(event);
        }
    };
    using Rows=std::vector<std::vector<double>>;
    Rows* out=nullptr;
    Slot slots[3];
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> result;
    UINT64* ticks=nullptr;
    UINT64 gpuHz=0, gpu=0, cpu=0;
    double last=0;
    int presenting=-1;
    static double frequency() {
        static const double hz=[] {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return double(f.QuadPart);
        }();
        return hz;
    }
    static double clock_ms() {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return 1000.*t.QuadPart/frequency();
    }
    template<class Renderer>
    void init(Renderer& r, ID3D11Device* device, Rows& rows, bool dispatch=false) {
        static_assert(Renderer::slots==3);
        out=&rows;
        rows.reserve(4096);
        Renderer::check(r.queue->GetTimestampFrequency(&gpuHz),"timestamp frequency");
        if (!gpuHz) throw std::runtime_error("Missing GPU clock");
        D3D12_QUERY_HEAP_DESC d{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,dispatch?15u:12u,0};
        Renderer::check(r.dev->CreateQueryHeap(&d,IID_PPV_ARGS(&heap)),"timing heap");
        BYTE* ptr=nullptr;
        result=r.buffer(d.Count*sizeof(UINT64),false,&ptr);
        ticks=reinterpret_cast<UINT64*>(ptr);
        if (r.compute) {
            if (dispatch) throw std::runtime_error("Independent marker requires direct proxy");
            Renderer::check(r.compute->GetTimestampFrequency(&async.hz),"compute clock frequency");
            if (!async.hz) throw std::runtime_error("Missing compute clock");
            d.Count=12;
            Renderer::check(r.dev->CreateQueryHeap(&d,IID_PPV_ARGS(&async.heap)),"compute timing heap");
            async.result=r.buffer(d.Count*sizeof(UINT64),false,&ptr);
            async.ticks=reinterpret_cast<UINT64*>(ptr);
        }
        if (dispatch) for (UINT i=0;i<3;++i) {
            auto& s=slots[i];
            constexpr auto type=D3D12_COMMAND_LIST_TYPE_DIRECT;
            Renderer::check(r.dev->CreateCommandAllocator(type,IID_PPV_ARGS(&s.allocator)),"probe allocator");
            Renderer::check(r.dev->CreateCommandList(0,type,s.allocator.Get(),nullptr,IID_PPV_ARGS(&s.marker)),
                            "probe list");
            s.marker->EndQuery(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,12+i);
            s.marker->ResolveQueryData(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,12+i,1,
                                       result.Get(),(12+i)*sizeof(UINT64));
            Renderer::check(s.marker->Close(),"close probe");
        }
        if (!r.interop) for (auto& s:slots) {
            s.event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            s.witness=std::make_unique<hexen::CompletionProbe>();
            if (!s.event || !s.witness->start(s.event,clock_ms))
                throw std::runtime_error("Missing capture fence observer");
            D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT,0};
            Renderer::check(device->CreateQuery(&q,&s.disjoint),"capture clock");
            q.Query=D3D11_QUERY_TIMESTAMP;
            Renderer::check(device->CreateQuery(&q,&s.before),"copy start");
            Renderer::check(device->CreateQuery(&q,&s.after),"copy end");
        }
    }
    void collect(UINT i, ID3D11DeviceContext* ctx) {
        auto& s=slots[i];
        const auto& m=s.sample;
        if (!m.present || out->size()>=90000) return;
        double copy=-1, ready=-1;
        if (s.witness) {
            ready=s.witness->observed();
            UINT64 a=0,b=0;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT f{};
            constexpr auto flags=D3D11_ASYNC_GETDATA_DONOTFLUSH;
            if (ctx->GetData(s.disjoint.Get(),&f,sizeof(f),flags)==S_OK && !f.Disjoint && f.Frequency &&
                ctx->GetData(s.before.Get(),&a,sizeof(a),flags)==S_OK &&
                ctx->GetData(s.after.Get(),&b,sizeof(b),flags)==S_OK && b>=a)
                copy=double(b-a)*1000./f.Frequency;
        }
        auto gpu_ms=[&](UINT k) {
            if (m.async_cpu && (k%4<2 || m.resolve)) {
                auto t=async.ticks[k];
                return t ? double(m.async_cpu)*1000./frequency() +
                           (double(t)-double(m.async_gpu))*1000./async.hz : -1.;
            }
            auto t=ticks[k];
            return t ? double(m.cpu)*1000./frequency() + (double(t)-double(m.gpu))*1000./gpuHz : -1.;
        };
        const UINT q=4*i;
        out->push_back({m.begin,ready,copy,m.submit,gpu_ms(q),gpu_ms(q+1),m.second,gpu_ms(q+2),gpu_ms(q+3),m.present});
        if (m.resolve) {
            // Keep column 8 as the final GPU marker. The direct queue owns
            // the copy, so translate those ticks with its own calibration.
            auto direct=[&](UINT k) {
                return ticks[k] ? double(m.cpu)*1000./frequency() +
                    (double(ticks[k])-double(m.gpu))*1000./gpuHz : -1.;
            };
            auto& row=out->back();
            const double compute_end=row[8];
            row[8]=direct(q+3);
            row.insert(row.end(),{m.copy_submit,direct(q+2),compute_end});
        } else if (s.marker) {
            out->back().push_back(m.probe);
            out->back().push_back(gpu_ms(12+i));
        }
    }
    template<class Renderer> void begin(Renderer& r,UINT i) {
        collect(i,r.capture_ctx.Get());
        auto& s=slots[i];
        if (clock_ms()-last>1000 || !cpu) {
            Renderer::check(r.queue->GetClockCalibration(&gpu,&cpu),"GPU calibration");
            if (async.heap)
                Renderer::check(r.compute->GetClockCalibration(&async.gpu,&async.cpu),"compute calibration");
            last=clock_ms();
        }
        s.sample={};
        s.sample.gpu=gpu;
        s.sample.cpu=cpu;
        if (s.marker) {
            // Prior work on the same queue remains visible. This list has
            // no dependency on the current WGC surface or capture fence.
            ID3D12CommandList* lists[]={s.marker.Get()};
            s.sample.probe=clock_ms();
            r.queue->ExecuteCommandLists(1,lists);
            // Even a rejected crop or cancelled frame must retire the list.
            Renderer::check(r.queue->Signal(r.completed.Get(),++r.serial),"probe retirement");
            r.ring[i].done=r.serial;
        }
        if (s.witness) {
            ResetEvent(s.event);
            s.witness->watch(r.serial+1);
            Renderer::check(r.acquired->SetEventOnCompletion(r.serial+1,s.event),"capture completion event");
            r.capture_ctx->Begin(s.disjoint.Get());
            r.capture_ctx->End(s.before.Get());
        }
        s.sample.begin=clock_ms();
    }
    void copied(UINT i,ID3D11DeviceContext* ctx) {
        ctx->End(slots[i].after.Get());
        ctx->End(slots[i].disjoint.Get());
    }
    void compute_mark(ID3D12GraphicsCommandList* cmd,UINT i,UINT point) {
        auto& m=slots[i].sample;
        m.async_gpu=async.gpu;
        m.async_cpu=async.cpu;
        m.resolve=point>=2;
        const UINT index=4*i+point;
        cmd->EndQuery(async.heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,index);
        if (point%2) cmd->ResolveQueryData(async.heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,index-1,2,
                                          async.result.Get(),(index-1)*sizeof(UINT64));
    }
    void mark(ID3D12GraphicsCommandList* cmd, UINT i, UINT index) {
        cmd->EndQuery(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i*4+index);
    }
    void resolve(ID3D12GraphicsCommandList* cmd, UINT i) {
        const UINT skip=slots[i].sample.async_cpu ? 2 : 0;
        cmd->ResolveQueryData(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i*4+skip,4-skip,result.Get(),(i*4+skip)*sizeof(UINT64));
    }
    void submitting_copy(UINT i) { slots[i].sample.copy_submit=clock_ms(); }
    void submitting(UINT i,bool second,bool proxy) {
        auto& s=slots[i].sample;
        (second?s.second:s.submit)=clock_ms();
        presenting=proxy ? -1 : int(i);
    }
    void present() {
        if (presenting>=0) slots[presenting].sample.present=clock_ms();
        presenting=-1;
    }
};
