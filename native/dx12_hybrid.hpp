#pragma once
#include "dx12_queue_trace.hpp"
#include "submission_window.hpp"
// Native FP16 DX12 Hybrid renderer. The default imports owned crops.
// In the timed 11on12 trial WGC and rendering share a single direct queue.
struct Dx12Hybrid {
    enum class Work { Full, Blit, Draw, Proxy };
    Work work=Work::Full;
    using Resource = ComPtr<ID3D12Resource>;
    static constexpr auto fmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
    static constexpr UINT slots = 3, pitch = 384 * 8, gridBytes = pitch * 224;
    struct Slot {
        Resource base, compact, flow, edit, guide, upload, read;
        ComPtr<ID3D11Texture2D> capture;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12CommandAllocator> compute_alloc;
        ComPtr<ID3D12GraphicsCommandList> compute_list;
        BYTE *write = nullptr, *mapped = nullptr;
        uint64_t done = 0, input = 0, proxy = 0;
        bool async_proxy=false;
        unsigned generation=0;
        double submitted=0, delta=0;
        int origin_x=0, origin_y=0;
    };
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandQueue> compute;
    ComPtr<ID3D12Fence> proxy_done;
    ComPtr<ID3D12RootSignature> compute_root;
    ComPtr<ID3D12PipelineState> compute_pso;
    hexen::ProxyRouter router;
    hexen::ProxyRouter::Stats* selection=nullptr;
    ID3D12Fence* proxy_fence(UINT i) const {
        return ring[i].async_proxy ? proxy_done.Get() : completed.Get();
    }
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Fence> completed, acquired;
    ComPtr<ID3D11Fence> ready;
    ComPtr<ID3D11DeviceContext4> capture_ctx;
    ComPtr<ID3D11On12Device2> interop;
    std::unique_ptr<Dx12QueueTrace> trace;
    using Window=hexen::SubmissionWindow;
    struct Schedule {
        Window policy;
        Window::Mode mode;
        Window::Stats& stats;
        ComPtr<ID3D12QueryHeap> heap;
        Resource result;
        UINT64 *ticks=nullptr, hz=0, gpu=0, cpu=0, fence=0;
        double calibrated=0, submitted=0;
        UINT slot=0;
        HANDLE timer=nullptr;
        Schedule(Dx12Hybrid& r, Window::Mode m, Window::Stats& counters) : mode(m), stats(counters) {
            check(r.queue->GetTimestampFrequency(&hz),"scheduler clock");
            if (!hz) throw std::runtime_error("Missing scheduler clock");
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,slots,0};
            check(r.dev->CreateQueryHeap(&desc,IID_PPV_ARGS(&heap)),"scheduler timestamps");
            BYTE* data=nullptr;
            result=r.buffer(slots*sizeof(UINT64),false,&data);
            ticks=reinterpret_cast<UINT64*>(data);
            if (mode==Window::Pace) {
                timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE|SYNCHRONIZE);
                if (!timer) throw std::runtime_error("Missing scheduler timer");
            }
        }
        ~Schedule() { if (timer) CloseHandle(timer); }
        void stamp(Dx12Hybrid& r, ID3D12GraphicsCommandList* cmd, UINT i) {
            submitted=Dx12QueueTrace::clock_ms();
            if (!cpu || submitted-calibrated>1000) {
                check(r.queue->GetClockCalibration(&gpu,&cpu),"scheduler calibration");
                calibrated=submitted;
            }
            slot=i;
            fence=r.serial;
            cmd->EndQuery(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i);
            cmd->ResolveQueryData(heap.Get(),D3D12_QUERY_TYPE_TIMESTAMP,i,1,result.Get(),i*sizeof(UINT64));
        }
        void admit(Dx12Hybrid& r) {
            r.split_proxy=false;
            if (!fence) return;
            const bool busy=r.retired()<fence;
            // Consume once, including cancelled checkouts. Never sample
            // readback memory from a pending slot.
            fence=0;
            ++stats.checks;
            stats.pending+=busy;
            const double now=Dx12QueueTrace::clock_ms();
            const double lead=busy ? 0. : now-(double(cpu)*1000./Dx12QueueTrace::frequency()
                               +(double(ticks[slot])-double(gpu))*1000./hz);
            auto d=policy.decide(mode,now-submitted,lead,busy);
            stats.hot+=policy.pressure>0;
            r.split_proxy=d.split;
            stats.splits+=d.split;
            if (!d.wait_ms) return;
            LARGE_INTEGER due{};
            due.QuadPart=-LONGLONG(d.wait_ms*10000);
            if (!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE) ||
                WaitForSingleObject(timer,6)!=WAIT_OBJECT_0) ++stats.misses;
            const double cost=Dx12QueueTrace::clock_ms()-now;
            ++stats.delayed;
            stats.total_ms+=cost;
            stats.max_ms=std::max(stats.max_ms,cost);
        }
    };
    std::unique_ptr<Schedule> schedule;
    static void create_queue(ID3D12Device* device, ComPtr<ID3D12CommandQueue>& target,bool high) {
        D3D12_COMMAND_QUEUE_DESC desc{};
        if (high) {
            D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY query{desc.Type,D3D12_COMMAND_QUEUE_PRIORITY_HIGH,FALSE};
            check(device->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY,&query,sizeof query),"priority probe");
            if (!query.PriorityForTypeIsSupported)
                throw std::runtime_error("DX12 high priority unsupported");
            desc.Priority=D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
        }
        check(device->CreateCommandQueue(&desc,IID_PPV_ARGS(&target)), "direct queue");
        if (target->GetDesc().Priority!=desc.Priority)
            throw std::runtime_error("DX12 priority mismatch");
    }
    static void create_capture(ComPtr<ID3D11Device>& device, ComPtr<ID3D11DeviceContext>& context,
                               ComPtr<ID3D12CommandQueue>& direct,bool high=false) {
        ComPtr<ID3D12Device> d;
        check(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&d)), "capture device");
        create_queue(d.Get(),direct,high);
        IUnknown* queues[]={direct.Get()};
        check(D3D11On12CreateDevice(d.Get(),D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,queues,1,0,
                                    &device,&context,nullptr), "capture interop");
    }
    // One local lease per checked-out WGC frame. The renderer and the frame
    // both outlive it. A cancelled split must still return the proxy fence.
    struct Lease {
        Dx12Hybrid* owner=nullptr;
        Slot* slot=nullptr;
        Resource image;
        ComPtr<ID3D11Texture2D> src;
        Lease()=default;
        Lease(const Lease&)=delete;
        Lease& operator=(const Lease&)=delete;
        HRESULT release() noexcept {
            if (!owner) return S_OK;
            auto fence=owner->completed.Get();
            UINT64 value=slot->done;
            HRESULT hr=owner->interop->ReturnUnderlyingResource(src.Get(),value?1:0,&value,&fence);
            image.Reset();
            src.Reset();
            owner=nullptr;
            return hr;
        }
        ~Lease() { release(); }
    };
    ComPtr<ID3D12DescriptorHeap> srv, rtv;
    Slot ring[slots];
#ifdef HEXEN_DX12_REPLAY
    Resource snapshot;
    BYTE *pixels = nullptr;
    UINT stride = 0;
#endif
    UINT si = 0, ri = 0, width = 0, height = 0;
    int pending = -1;
    bool split_proxy = false;
    uint64_t serial = 0;
    static void check(HRESULT hr, const char *name) {
        if (FAILED(hr)) {
            char code[32];
            std::snprintf(code, sizeof(code), " (0x%08lx)", hr);
            throw std::runtime_error(std::string("DX12 ") + name + code);
        }
    }
    template <class T> void share(ID3D12DeviceChild *obj, T open) {
        HANDLE handle = nullptr;
        check(dev->CreateSharedHandle(obj, nullptr, GENERIC_ALL, nullptr, &handle), "export");
        HRESULT hr = open(handle);
        CloseHandle(handle);
        check(hr, "WGC interop");
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(ID3D12DescriptorHeap *h, UINT index, UINT stride) {
        auto p = h->GetCPUDescriptorHandleForHeapStart();
        p.ptr += index * stride;
        return p;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE target(UINT index) { return cpu(rtv.Get(), index, ri); }
    void heap(ComPtr<ID3D12DescriptorHeap> &h, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{
            type, count,
            visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        check(dev->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&h)), "descriptor heap");
    }
    Resource buffer(UINT bytes, bool upload, BYTE **ptr) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Resource b;
        check(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                           upload ? D3D12_RESOURCE_STATE_GENERIC_READ
                                                  : D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr, IID_PPV_ARGS(&b)),
              "buffer");
        D3D12_RANGE none{0, 0};
        check(b->Map(0, upload ? &none : nullptr, reinterpret_cast<void **>(ptr)), "map");
        return b;
    }
    Resource texture(UINT w, UINT h, bool shared = false, bool render = false, bool uav = false) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.Format = fmt;
        d.DepthOrArraySize = d.MipLevels = d.SampleDesc.Count = 1;
        d.Flags = shared   ? D3D12_RESOURCE_FLAGS(D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                                                  D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
                  : render ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
                           : D3D12_RESOURCE_FLAG_NONE;
        if (uav) d.Flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        Resource t;
        check(dev->CreateCommittedResource(&hp, shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE, &d,
                                           shared || uav ? D3D12_RESOURCE_STATE_COMMON
                                                  : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                           nullptr, IID_PPV_ARGS(&t)),
              "texture");
        return t;
    }
    void pipeline(ID3DBlob *vs, ID3DBlob *ps) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
        D3D12_ROOT_PARAMETER param[3]{};
        for (UINT i = 0; i < 2; i++) {
            param[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            param[i].Constants = {i, 0, 8};
            param[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        param[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param[2].DescriptorTable = {1, &range};
        param[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rs{3, param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> data, error;
        check(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &data, &error), "serialize");
        check(
            dev->CreateRootSignature(0, data->GetBufferPointer(), data->GetBufferSize(), IID_PPV_ARGS(&root)),
            "signature");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
        p.pRootSignature = root.Get();
        p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        p.SampleMask = UINT_MAX;
        p.SampleDesc.Count = 1;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        auto &b = p.BlendState.RenderTarget[0];
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_ZERO;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        p.NumRenderTargets = 1;
        p.RTVFormats[0] = fmt;
        check(dev->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pso)), "PSO");
    }
    void compute_pipeline(ID3DBlob *cs) {
        if (!interop) throw std::runtime_error("Compute proxy requires direct WGC");
        D3D12_COMMAND_QUEUE_DESC desc{};
        desc.Type=D3D12_COMMAND_LIST_TYPE_COMPUTE;
        check(dev->CreateCommandQueue(&desc,IID_PPV_ARGS(&compute)), "compute queue");
        check(dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&proxy_done)), "compute fence");
        D3D12_DESCRIPTOR_RANGE ranges[2]{{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,1,0,0,0}};
        D3D12_ROOT_PARAMETER params[4]{};
        for (UINT n=0;n<2;++n) {
            params[n].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[n].Constants={n,0,8};
            params[n+2].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[n+2].DescriptorTable={1,&ranges[n]};
        }
        D3D12_ROOT_SIGNATURE_DESC rs{4,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob,err;
        check(D3D12SerializeRootSignature(&rs,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&err),"compute root");
        check(dev->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),
                                       IID_PPV_ARGS(&compute_root)), "compute signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
        p.pRootSignature=compute_root.Get();
        p.CS={cs->GetBufferPointer(),cs->GetBufferSize()};
        check(dev->CreateComputePipelineState(&p,IID_PPV_ARGS(&compute_pso)), "compute proxy PSO");
    }
    Dx12Hybrid(IDXGIAdapter *adapter, ID3D11Device *capture, ID3D11DeviceContext *ctx, UINT w, UINT h,
               ID3DBlob *vs, ID3DBlob *ps, ID3D12CommandQueue *direct=nullptr,bool high=false,
               bool isolate=false, ID3DBlob* cs=nullptr, hexen::ProxyRouter::Stats* stats=nullptr)
        : selection(stats), width(w), height(h) {
        if (stats && !cs) throw std::runtime_error("Missing adaptive compute shader");
        ComPtr<ID3D11Device5> bridge;
        check(ctx->QueryInterface(IID_PPV_ARGS(&capture_ctx)), "D3D11 context");
        if (direct) {
            check(direct->GetDevice(IID_PPV_ARGS(&dev)), "capture queue device");
            // Unwrap inserts the source dependencies onto the actual consuming
            // queue. The lease returns its retirement fence to 11on12.
            if (isolate) create_queue(dev.Get(),queue,high);
            else queue=direct;
            check(capture->QueryInterface(IID_PPV_ARGS(&interop)), "11on12 checkout");
        } else {
            check(capture->QueryInterface(IID_PPV_ARGS(&bridge)), "D3D11 device");
            check(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)), "device");
            create_queue(dev.Get(),queue,high);
            check(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&acquired)), "capture fence");
            share(acquired.Get(), [&](HANDLE h) { return bridge->OpenSharedFence(h, IID_PPV_ARGS(&ready)); });
        }
        check(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&completed)), "completion");
        pipeline(vs, ps);
        if (cs) compute_pipeline(cs);
        heap(srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, slots * (cs?16:15), true);
        heap(rtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, slots * 3, false);
        si = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        ri = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (UINT i = 0; i < slots; ++i) {
            auto &s = ring[i];
            if (!interop) {
                s.base = texture(w, h, true);
                share(s.base.Get(),
                      [&](HANDLE v) { return bridge->OpenSharedResource1(v, IID_PPV_ARGS(&s.capture)); });
            }
            s.compact = texture(384, 416, false, !cs || selection, cs!=nullptr);
            s.flow = texture(24, 14, false, true);
            s.edit = texture(384, 224);
            s.guide = texture(384, 224);
            s.upload = buffer(2 * gridBytes, true, &s.write);
            s.read = buffer(pitch * 416, false, &s.mapped);
            if (cs) {
                dev->CreateUnorderedAccessView(s.compact.Get(),nullptr,nullptr,cpu(srv.Get(),15*slots+i,si));
                constexpr auto type=D3D12_COMMAND_LIST_TYPE_COMPUTE;
                check(dev->CreateCommandAllocator(type,IID_PPV_ARGS(&s.compute_alloc)),"proxy allocator");
                check(dev->CreateCommandList(0,type,s.compute_alloc.Get(),compute_pso.Get(),
                                             IID_PPV_ARGS(&s.compute_list)),"proxy list");
                check(s.compute_list->Close(),"close proxy");
            }
            if (!cs || selection) dev->CreateRenderTargetView(s.compact.Get(), nullptr, target(3 * i));
            dev->CreateRenderTargetView(s.flow.Get(), nullptr, target(3 * i + 1));
            D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
            desc.Format = fmt;
            desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            desc.Texture2D.MipLevels = 1;
            for (UINT pass = 0; pass < 3; ++pass) {
                ID3D12Resource *inputs[] = {s.base.Get(), pass ? s.edit.Get() : nullptr,
                                            pass ? s.guide.Get() : nullptr, pass ? s.compact.Get() : nullptr,
                                            pass == 2 ? s.flow.Get() : nullptr};
                for (UINT k = 0; k < 5; ++k)
                    dev->CreateShaderResourceView(inputs[k], &desc,
                                                  cpu(srv.Get(), 15 * i + 5 * pass + k, si));
            }
            check(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator)),
                  "allocator");
            check(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.allocator.Get(), pso.Get(),
                                         IID_PPV_ARGS(&s.list)),
                  "list");
            check(s.list->Close(), "initial close");
        }
    }
    Dx12Hybrid(const Dx12Hybrid &) = delete;
    ~Dx12Hybrid() {
        if (!serial)
            return;
        // Queue a terminal fence after the last Present before retiring buffers.
        if (FAILED(queue->Signal(completed.Get(), ++serial)))
            return;
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (event) {
            if (SUCCEEDED(completed->SetEventOnCompletion(serial, event)) &&
                WaitForSingleObject(event, 2000)==WAIT_OBJECT_0 && trace &&
                completed->GetCompletedValue()!=UINT64_MAX) {
                for (UINT i=0;i<slots;i++) trace->collect(i,capture_ctx.Get());
            }
            CloseHandle(event);
        }
    }
    uint64_t retired() {
        auto n = completed->GetCompletedValue();
        if (n == UINT64_MAX)
            throw std::runtime_error("DX12 device removed");
        return n;
    }
    static void barrier(Slot &s, ID3D12Resource *t, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {t, 0, from, to};
        s.list->ResourceBarrier(1, &b);
    }
    static D3D12_TEXTURE_COPY_LOCATION location(ID3D12Resource *r, UINT rows = 0, UINT offset = 0) {
        D3D12_TEXTURE_COPY_LOCATION l{};
        l.pResource = r;
        if (rows) {
            l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            l.PlacedFootprint = {offset, {fmt, 384, rows, 1, pitch}};
        }
        return l;
    }
    bool begin(ID3D11Texture2D *src, UINT x, UINT y, Lease* lease=nullptr) {
        pending = -1;
        auto done = retired();
        auto acquired_value = acquired ? acquired->GetCompletedValue() : 0;
        for (UINT n = 0; n < slots; ++n) {
            UINT i = (serial + n) % slots;
            auto &s = ring[i];
            if (s.done > done || s.input > acquired_value)
                continue;
            if (trace) trace->begin(*this,i);
            if (interop) {
                D3D11_TEXTURE2D_DESC td{};
                src->GetDesc(&td);
                if (!lease || lease->owner || width>td.Width || height>td.Height ||
                    x>td.Width-width || y>td.Height-height ||
                    td.Format!=fmt || td.ArraySize!=1 || td.SampleDesc.Count!=1 ||
                    !(td.BindFlags & D3D11_BIND_SHADER_RESOURCE) ||
                    (td.MiscFlags & (D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX | D3D11_RESOURCE_MISC_GDI_COMPATIBLE)))
                    throw std::runtime_error("DX12 direct input needs a valid FP16 Window WGC region");
                // Bind the decision to this retired slot before checkout.
                // The device, chain and other in-flight frames stay untouched.
                s.async_proxy=bool(compute);
                if (selection) {
                    const double now=Dx12QueueTrace::clock_ms();
                    s.delta=router.previous ? now-router.previous : 0;
                    s.async_proxy=router.begin(now,*selection);
                    s.generation=router.epoch;
                    s.submitted=now;
                }
                check(interop->UnwrapUnderlyingResource(src,s.async_proxy ? compute.Get() : queue.Get(),
                                                         IID_PPV_ARGS(&lease->image)), "borrow WGC");
                lease->src=src;
                lease->owner=this;
                lease->slot=&s;
                capture_ctx->Flush();
                if (lease->image->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
                    throw std::runtime_error("DX12 WGC input cannot be sampled");
                // All three passes use t0. Only rewrite retired descriptors.
                // Read-only SRV promotion from COMMON decays on Execute.
                D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                view.Format=fmt;
                view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
                view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                view.Texture2D.MipLevels=1;
                for (UINT pass=work==Work::Blit ? 3u : 0u;pass<3;pass++)
                    dev->CreateShaderResourceView(lease->image.Get(),&view,cpu(srv.Get(),15*i+5*pass,si));
                s.origin_x=int(x);
                s.origin_y=int(y);
                ++serial;
                pending=int(i);
                return true;
            }
            D3D11_BOX box{x, y, 0, x + width, y + height, 1};
            capture_ctx->CopySubresourceRegion(s.capture.Get(), 0, 0, 0, 0, src, 0, &box);
            if (trace) trace->copied(i,capture_ctx.Get());
            check(capture_ctx->Signal(ready.Get(), ++serial), "capture signal");
            capture_ctx->Flush();
            // Retire even if an intervening change cancels reconstruction.
            check(queue->Wait(acquired.Get(), serial), "wait for crop");
            s.input = serial;
            pending = int(i);
            return true;
        }
        return false;
    }
    template <class Settings, class Pose>
    void compact_compute(UINT i, Settings params, Pose pose) {
        auto &s=ring[i];
        auto* cmd=s.compute_list.Get();
        check(s.compute_alloc->Reset(),"reset proxy allocator");
        check(cmd->Reset(s.compute_alloc.Get(),compute_pso.Get()),"reset proxy");
        cmd->SetComputeRootSignature(compute_root.Get());
        ID3D12DescriptorHeap* heaps[]={srv.Get()};
        cmd->SetDescriptorHeaps(1,heaps);
        pose.cx=s.origin_x;
        pose.cy=s.origin_y;
        cmd->SetComputeRoot32BitConstants(0,8,&params,0);
        cmd->SetComputeRoot32BitConstants(1,8,&pose,0);
        auto table=srv->GetGPUDescriptorHandleForHeapStart();
        table.ptr+=si*15*i;
        cmd->SetComputeRootDescriptorTable(2,table);
        table=srv->GetGPUDescriptorHandleForHeapStart();
        table.ptr+=si*(15*slots+i);
        cmd->SetComputeRootDescriptorTable(3,table);
        auto transition=[&](D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after) {
            D3D12_RESOURCE_BARRIER b{};
            b.Transition={s.compact.Get(),0,before,after};
            cmd->ResourceBarrier(1,&b);
        };
        transition(D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmd->Dispatch(384/8,416/8,1);
        transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto from=location(s.compact.Get()),to=location(s.read.Get(),416);
        cmd->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        transition(D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        check(cmd->Close(),"close proxy list");
        ID3D12CommandList* lists[]={cmd};
        compute->ExecuteCommandLists(1,lists);
        check(compute->Signal(proxy_done.Get(),serial),"retire compute");
        s.proxy=serial;
        // The presenter samples both textures only after compute. Retire even
        // a cancelled frame on the ordinary fence used by the WGC lease.
        check(queue->Wait(proxy_done.Get(),serial),"join proxy");
        check(queue->Signal(completed.Get(),serial),"retire joined proxy");
        s.done=serial;
    }
    template <class Settings, class Pose>
    void render(IDXGISwapChain1 *chain, Settings params, Pose pose, bool accepted, bool refine,
                const void *edits, const void *guides, bool proxy_only = false,
                ID3D12Resource* borrowed=nullptr) {
        if (pending < 0)
            throw std::runtime_error("DX12 missing source");
        const bool blit=work==Work::Blit;
        if (work!=Work::Full && (!interop || split_proxy || proxy_only || accepted || refine ||
                                (blit && !borrowed)))
            throw std::runtime_error("Invalid direct passthrough");
        UINT i = UINT(pending);
        auto &s = ring[i];
        if (s.async_proxy && proxy_only) {
            compact_compute(i,params,pose);
            return;
        }
        if (compute && (!split_proxy || work!=Work::Full || trace))
            throw std::runtime_error("Compute proxy needs a split frame without direct timestamps");
        ComPtr<IDXGISwapChain3> swap;
        Resource back;
        if (!proxy_only) {
            check(chain->QueryInterface(IID_PPV_ARGS(&swap)), "flip chain");
            check(swap->GetBuffer(swap->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back)), "back buffer");
            if (!blit) dev->CreateRenderTargetView(back.Get(), nullptr, target(3 * i + 2));
        }
        // A split frame appends a second command list to this allocator.
        // Reset the allocator only on first use of a fully retired slot.
        if (!split_proxy || proxy_only || s.async_proxy)
            check(s.allocator->Reset(), "reset allocator");
        auto *cmd = s.list.Get();
        check(cmd->Reset(s.allocator.Get(), blit ? nullptr : pso.Get()), "reset list");
        if (!blit) {
            cmd->SetGraphicsRootSignature(root.Get());
            ID3D12DescriptorHeap *heaps[] = {srv.Get()};
            cmd->SetDescriptorHeaps(1, heaps);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
        auto draw = [&](UINT pass, int w, int h, int action, Pose a) {
            // Original crops are already rebased. Direct t0 is the full
            // capture surface, including the non-client window border.
            a.cx=s.origin_x;
            a.cy=s.origin_y;
            params.out_width = w;
            params.out_height = h;
            params.action = action;
            D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            D3D12_RECT rect{0, 0, w, h};
            cmd->RSSetViewports(1, &vp);
            cmd->RSSetScissorRects(1, &rect);
            auto rt = target(3 * i + pass);
            cmd->OMSetRenderTargets(1, &rt, FALSE, nullptr);
            auto table = srv->GetGPUDescriptorHandleForHeapStart();
            table.ptr += si * (15 * i + 5 * pass);
            cmd->SetGraphicsRoot32BitConstants(0, 8, &params, 0);
            cmd->SetGraphicsRoot32BitConstants(1, 8, &a, 0);
            cmd->SetGraphicsRootDescriptorTable(2, table);
            cmd->DrawInstanced(3, 1, 0, 0);
        };
        constexpr auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
        constexpr auto copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto present = D3D12_RESOURCE_STATE_PRESENT;
        auto execute = [&] {
            check(cmd->Close(), "close");
            ID3D12CommandList *lists[] = {cmd};
            if (trace) trace->submitting(i,split_proxy && !proxy_only,proxy_only);
            queue->ExecuteCommandLists(1, lists);
            check(queue->Signal(completed.Get(), serial), "retire");
            s.done = serial;
        };
        if (blit || work==Work::Draw) {
            if (trace) { trace->mark(cmd,i,0); trace->mark(cmd,i,1); }
            s.proxy=0;
        } else if (!split_proxy || proxy_only) {
            if (trace) trace->mark(cmd,i,0);
            // The simultaneous-access input promotes to SRV and decays at Execute.
            // The dual-use texture returns to COMMON on either queue. The
            // following list's implicit read promotion decays at Execute.
            const auto initial=selection ? D3D12_RESOURCE_STATE_COMMON : read;
            barrier(s, s.compact.Get(), initial, rt);
            draw(0, 384, 416, 1, Pose{});
            barrier(s, s.compact.Get(), rt, copy);
            auto src = location(s.compact.Get()), dst = location(s.read.Get(), 416);
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            barrier(s, s.compact.Get(), copy, initial);
            if (trace) trace->mark(cmd,i,1);
            s.proxy = serial;
            if (proxy_only) {
                // Retire the proxy even when the presentation never happens.
                execute();
                return;
            }
        } else {
            if (s.proxy != serial)
                throw std::runtime_error("DX12 stale proxy");
            ++serial;
        }
        if (trace) trace->mark(cmd,i,2);
        if (accepted) {
            auto upload = [&](ID3D12Resource *t, const void *data, UINT off) {
                std::memcpy(s.write + off, data, gridBytes);
                barrier(s, t, read, D3D12_RESOURCE_STATE_COPY_DEST);
                auto a = location(s.upload.Get(), 224, off), b = location(t);
                cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
                barrier(s, t, D3D12_RESOURCE_STATE_COPY_DEST, read);
            };
            upload(s.edit.Get(), edits, 0);
            upload(s.guide.Get(), guides, gridBytes);
        }
        if (refine) {
            barrier(s, s.flow.Get(), read, rt);
            draw(1, 24, 14, 2, pose);
            barrier(s, s.flow.Get(), rt, read);
            pose.regional |= 4;
        }
        const auto outputState=blit ? D3D12_RESOURCE_STATE_COPY_DEST : rt;
        barrier(s, back.Get(), present, outputState);
        if (blit) {
            // COMMON promotes to COPY_SOURCE and decays at Execute. The
            // opaque chain ignores alpha. Keep the exact WGC client crop.
            const UINT x=UINT(s.origin_x),y=UINT(s.origin_y);
            const D3D12_BOX box{x,y,0,x+width,y+height,1};
            auto dst=location(back.Get()),src=location(borrowed);
            cmd->CopyTextureRegion(&dst,0,0,0,&src,&box);
        } else {
            int outputAction = accepted ? 7 : 0;
#ifdef HEXEN_DX12_REPLAY
            if (pose.regional == -1)
                outputAction = 9;
            if (pose.regional == -2)
                outputAction = 10;
#endif
            draw(2, width, height, outputAction, pose);
        }
#ifdef HEXEN_DX12_REPLAY
        if (!snapshot) {
            stride = (width * 8 + 255) & ~255u;
            snapshot = buffer(stride * height, false, &pixels);
        }
        barrier(s, back.Get(), outputState, copy);
        auto a = location(back.Get()), b = location(snapshot.Get(), height);
        b.PlacedFootprint.Footprint.Width = width;
        b.PlacedFootprint.Footprint.RowPitch = stride;
        cmd->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
        barrier(s, back.Get(), copy, present);
#else
        barrier(s, back.Get(), outputState, present);
#endif
        if (trace) {
            trace->mark(cmd,i,3);
            trace->resolve(cmd,i);
        }
        if (schedule) schedule->stamp(*this,cmd,i);
        execute();
        pending = -1;
    }
};
