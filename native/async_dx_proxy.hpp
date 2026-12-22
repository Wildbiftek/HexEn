#pragma once
// Direct WGC -> D3D12 compact proxy -> Vulkan. All access is ordered by
// shared timelines. Slot reuse requires both the final fence and CPU release.
struct DxProxy {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D11Fence> input;
    ComPtr<ID3D12Fence> ready, done;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12DescriptorHeap> views;
    UINT stride=0, w=0, h=0;
    bool uma=false, compactGrid=false;
    uint64_t sent=0;
    ComPtr<ID3D12QueryHeap> query;
    AsyncVk::DirectStats* stats=nullptr;
    double gpuMs=0,cpuMs=0;
    void timing(AsyncVk::DirectStats* counters) {
        D3D12_QUERY_HEAP_DESC q{D3D12_QUERY_HEAP_TYPE_TIMESTAMP,9,0};
        hr(device->CreateQueryHeap(&q,IID_PPV_ARGS(&query)),"DX12 time query");
        UINT64 hz=0;
        hr(queue->GetTimestampFrequency(&hz),"DX12 GPU clock");
        LARGE_INTEGER qpc{};
        QueryPerformanceFrequency(&qpc);
        gpuMs=1000./hz; cpuMs=1000./qpc.QuadPart;
        stats=counters;
    }
    AsyncVk::Frame settings{};
    struct Entry {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Resource> buffer;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        void* data=nullptr;
        UINT64 gpu=0,cpu=0,offset=0;
        double signal=0,submit=0;
        bool early=false;
    } slots[3];

    void openFence(ID3D11Fence* from,ID3D12Fence** to) {
        HANDLE handle=nullptr;
        hr(from->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&handle),"share proxy fence");
        HRESULT result=device->OpenSharedHandle(handle,IID_PPV_ARGS(to));
        CloseHandle(handle);
        hr(result,"open proxy fence");
    }
    void init(ID3D12Device* d,ID3D11Device5* source,ID3D11Fence* target,
              int width,int height,int a,int b,int x,int y,bool graphics,bool mapped,bool compact=false) {
        uma=mapped;
        compactGrid=uma&&compact;
        if(uma) {
            D3D12_FEATURE_DATA_ARCHITECTURE arch{};
            hr(d->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE,&arch,sizeof(arch)),"UMA query");
            if(!arch.UMA) throw std::runtime_error("UMA proxy requires unified memory");
        }
        device=d;
        w=std::max(a,x); h=b+y;
        settings.width=settings.outWidth=width; settings.height=settings.outHeight=height;
        settings.firstW=a; settings.firstH=b; settings.gridW=x; settings.gridH=y;
        settings.hdr=settings.rounded=1;
        hr(source->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&input)),"create proxy fence");
        openFence(input.Get(),ready.GetAddressOf());
        openFence(target,done.GetAddressOf());
        D3D12_COMMAND_QUEUE_DESC q{};
        q.Type=graphics?D3D12_COMMAND_LIST_TYPE_DIRECT:D3D12_COMMAND_LIST_TYPE_COMPUTE;
        hr(d->CreateCommandQueue(&q,IID_PPV_ARGS(&queue)),"compute proxy queue");
        D3D12_ROOT_PARAMETER params[4]{};
        for(UINT i=0;i<3;++i) {
            params[i].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[i].Constants={i,0,8};
        }
        D3D12_DESCRIPTOR_RANGE ranges[2]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0},
                                          {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,uma?2u:1u,0,0,1}};
        params[3].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable={2,ranges};
        D3D12_ROOT_SIGNATURE_DESC desc{4,params};
        ComPtr<ID3DBlob> bytes,log;
        hr(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,&log),"proxy signature");
        hr(d->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),
                                  IID_PPV_ARGS(&root)),"proxy root");
        const D3D_SHADER_MACRO defines[]={{"HEXEN_LIVE","1"},{"HEXEN_COMPUTE_PROXY","1"},
                                         {uma?"HEXEN_UMA_PROXY":nullptr,"1"},
                                         {compactGrid?"HEXEN_COMPACT_G2_ONLY":nullptr,"1"},{nullptr,nullptr}};
        static HMODULE dll=LoadLibraryExW(L"d3dcompiler_47.dll",nullptr,LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto compile=dll?reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll,"D3DCompile")):nullptr;
        if(!compile) throw std::runtime_error("Missing system compiler");
        auto result=compile(hexen::gpu::shaders,sizeof(hexen::gpu::shaders)-1,nullptr,defines,nullptr,
                               "csProxy","cs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&bytes,&log);
        if(FAILED(result) && log) std::fprintf(stderr,"%s",static_cast<char*>(log->GetBufferPointer()));
        hr(result,"compile shared compute shader");
        D3D12_COMPUTE_PIPELINE_STATE_DESC p{};
        p.pRootSignature=root.Get();
        p.CS={bytes->GetBufferPointer(),bytes->GetBufferSize()};
        hr(d->CreateComputePipelineState(&p,IID_PPV_ARGS(&pipeline)),"proxy pipeline");
        D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,9,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        hr(d->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&views)),"proxy descriptors");
        stride=d->GetDescriptorHandleIncrementSize(heap.Type);
    }
    void slot(int i,ID3D12Resource* grid) {
        auto& s=slots[i];
        auto type=queue->GetDesc().Type;
        hr(device->CreateCommandAllocator(type,IID_PPV_ARGS(&s.alloc)),"compute allocator");
        hr(device->CreateCommandList(0,type,s.alloc.Get(),nullptr,IID_PPV_ARGS(&s.list)),"compute list");
        hr(s.list->Close(),"initial proxy close");
        auto cpu=views->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr+=stride*(3*i+1);
        device->CreateUnorderedAccessView(grid,nullptr,nullptr,cpu);
        auto desc=grid->GetDesc();
        UINT64 size=0;
        device->GetCopyableFootprints(&desc,0,1,0,&s.layout,nullptr,nullptr,&size);
        const UINT expectedPitch=(compactGrid?UINT(settings.gridW):w)*8u;
        if(s.layout.Footprint.RowPitch!=expectedPitch) throw std::runtime_error("Unaligned compact width");
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buf{};
        buf.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;
        if(uma) size=UINT64(w)*h*8;
        s.offset=(size+7)&~UINT64(7);
        if(uma) {
            heap.Type=D3D12_HEAP_TYPE_CUSTOM;
            heap.CPUPageProperty=D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
            heap.MemoryPoolPreference=D3D12_MEMORY_POOL_L0;
            buf.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        }
        buf.Width=query?s.offset+24:size; buf.Height=buf.DepthOrArraySize=buf.MipLevels=buf.SampleDesc.Count=1;
        buf.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buf,uma?D3D12_RESOURCE_STATE_UNORDERED_ACCESS:D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr,IID_PPV_ARGS(&s.buffer)),"proxy readback");
        if(uma) {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
            view.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;
            view.Buffer.NumElements=w*h;
            view.Buffer.StructureByteStride=8;
            cpu.ptr+=stride;
            device->CreateUnorderedAccessView(s.buffer.Get(),nullptr,&view,cpu);
        }
        hr(s.buffer->Map(0,nullptr,&s.data),"proxy mapping");
    }
    void collect(int i) {
        auto& s=slots[i];
        if(!query || !s.submit) return;
        UINT64 stamps[3]{};
        memcpy(stamps,static_cast<BYTE*>(s.data)+s.offset,sizeof(stamps));
        const double first=s.cpu*cpuMs+(double(stamps[0])-double(s.gpu))*gpuMs;
        stats->dxTiming.push_back({s.signal,s.submit,first,(double(stamps[2])-double(stamps[0]))*gpuMs,s.early?1.:0.,
                                   (double(stamps[1])-double(stamps[0]))*gpuMs});
        s.submit=0;
    }
    void submit(int i,ID3D12Resource* frame,ID3D12Resource* grid,int x,int y,float white,uint64_t value) {
        auto& s=slots[i];
        hr(s.alloc->Reset(),"compute recycle");
        auto list=s.list.Get();
        hr(list->Reset(s.alloc.Get(),pipeline.Get()),"compute begin");
        auto cpu=views->GetCPUDescriptorHandleForHeapStart();
        auto gpu=views->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr+=stride*3*i;
        gpu.ptr+=stride*3*i;
        device->CreateShaderResourceView(frame,nullptr,cpu);
        ID3D12DescriptorHeap* heap=views.Get();
        list->SetDescriptorHeaps(1,&heap);
        list->SetComputeRootSignature(root.Get());
        settings.left=x; settings.top=y; settings.white=white;
        static_assert(sizeof(settings)==96);
        list->SetComputeRoot32BitConstants(0,8,&settings,0);
        list->SetComputeRoot32BitConstants(1,8,&settings.dx,0);
        list->SetComputeRoot32BitConstants(2,8,&settings.firstW,0);
        list->SetComputeRootDescriptorTable(3,gpu);
        auto transition=[&](ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER edge{};
            edge.Transition={resource,0,from,to};
            list->ResourceBarrier(1,&edge);
        };
        constexpr auto common=D3D12_RESOURCE_STATE_COMMON;
        constexpr auto read=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        constexpr auto write=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        constexpr auto copy=D3D12_RESOURCE_STATE_COPY_SOURCE;
        if(query) list->EndQuery(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,3*i);
        transition(frame,common,read);
        transition(grid,common,write);
        list->Dispatch((w+7)/8,(h+7)/8,1);
        transition(frame,read,common);
        if(query) list->EndQuery(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,3*i+1);
        if(uma) {
            transition(grid,write,common);
        } else {
            transition(grid,write,copy);
            D3D12_TEXTURE_COPY_LOCATION dst{},src{};
            dst.pResource=s.buffer.Get(); dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint=s.layout;
            src.pResource=grid; src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
            transition(grid,copy,common);
        }
        if(query) {
            list->EndQuery(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,3*i+2);
            if(uma) transition(s.buffer.Get(),write,D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResolveQueryData(query.Get(),D3D12_QUERY_TYPE_TIMESTAMP,3*i,3,s.buffer.Get(),s.offset);
            if(uma) transition(s.buffer.Get(),D3D12_RESOURCE_STATE_COPY_DEST,write);
        }
        hr(list->Close(),"compute close");
        if(query) {
            hr(queue->GetClockCalibration(&s.gpu,&s.cpu),"proxy calibration");
            const auto completed=ready->GetCompletedValue();
            if(completed==UINT64_MAX) throw std::runtime_error("Capture device removed");
            s.early=completed>=value;
            LARGE_INTEGER t{};
            QueryPerformanceCounter(&t);
            s.submit=t.QuadPart*cpuMs;
        }
        hr(queue->Wait(ready.Get(),value),"compute WGC wait");
        ID3D12CommandList* cmd=list;
        queue->ExecuteCommandLists(1,&cmd);
        hr(queue->Signal(done.Get(),value),"compute completion signal");
        sent=value;
    }
    HANDLE wake=nullptr;
    ~DxProxy(){ if(wake) CloseHandle(wake); }
    VkResult wait(uint64_t id) {
        if(!wake) wake=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if(!wake) throw std::runtime_error("DX12 completion event");
        const auto deadline=GetTickCount64()+250;
        for(;;) {
            auto value=done->GetCompletedValue();
            if(value==UINT64_MAX) throw std::runtime_error("DX12 completion device removed");
            if(value>=id) return VK_SUCCESS;
            const auto now=GetTickCount64();
            if(now>=deadline) return VK_TIMEOUT;
            hr(done->SetEventOnCompletion(id,wake),"proxy waiter");
            auto result=WaitForSingleObject(wake,DWORD(deadline-now));
            if(result==WAIT_TIMEOUT) return VK_TIMEOUT;
            if(result!=WAIT_OBJECT_0) throw std::runtime_error("DX12 proxy wait");
        }
    }
    void drain() noexcept {
        // Also cover a surface recreation between compute and Vulkan submit.
        if(!sent) return;
        // Even after an observer timeout the GPU owns the resources until
        // retirement. A device removal invalidates all unread timestamps.
        if(done->GetCompletedValue()<sent && FAILED(done->SetEventOnCompletion(sent,nullptr))) return;
        const auto completed=done->GetCompletedValue();
        if(query && completed!=UINT64_MAX && completed>=sent)
            for(int i=0;i<3;++i) collect(i);
    }
};
